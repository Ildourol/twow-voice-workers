// Standalone C++14 unit tests for include/workers_common/WorkerIpc.hpp.
// Zero external dependencies: builds and runs on Linux and Windows with only a C++14 compiler.

#include "workers_common/EspeakPhonemizer.hpp"
#include "workers_common/TtsBackendPolicy.hpp"
#include "workers_common/WorkerIpc.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace twow_voice;
using namespace twow_voice::worker;

int g_checks = 0;
int g_failures = 0;

void Fail(const char* file, int line, const std::string& msg) {
    ++g_failures;
    std::cerr << "FAIL " << file << ":" << line << ": " << msg << "\n";
}

template <typename T>
std::string Show(const T& v) {
    std::ostringstream os;
    os << v;
    return os.str();
}

std::string Show(std::uint8_t v) { return std::to_string(static_cast<unsigned>(v)); }
std::string Show(std::int8_t v) { return std::to_string(static_cast<int>(v)); }

std::string Show(const std::string& v) { return "\"" + v + "\""; }

std::string Show(const std::vector<std::uint8_t>& v) {
    std::ostringstream os;
    os << "[";
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) os << " ";
        os << std::hex << static_cast<unsigned>(v[i]);
    }
    os << "]";
    return os.str();
}

} // namespace

#define CHECK_TRUE(cond)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) Fail(__FILE__, __LINE__, std::string("expected true: ") + #cond);    \
    } while (0)

#define CHECK_FALSE(cond)                                                                 \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if ((cond)) Fail(__FILE__, __LINE__, std::string("expected false: ") + #cond);    \
    } while (0)

#define CHECK_EQ(actual, expected)                                                        \
    do {                                                                                  \
        ++g_checks;                                                                       \
        const auto _actual = (actual);                                                    \
        const auto _expected = (expected);                                                \
        if (!(_actual == _expected)) {                                                    \
            Fail(__FILE__, __LINE__,                                                      \
                 std::string(#actual " == " #expected " (got ") + Show(_actual) +         \
                     ", want " + Show(_expected) + ")");                                  \
        }                                                                                 \
    } while (0)

#define CHECK_STREQ(actual, expected)                                                     \
    do {                                                                                  \
        ++g_checks;                                                                       \
        const std::string _actual = (actual);                                             \
        const std::string _expected = (expected);                                         \
        if (_actual != _expected) {                                                       \
            Fail(__FILE__, __LINE__,                                                      \
                 std::string(#actual " == " #expected " (got ") + Show(_actual) +         \
                     ", want " + Show(_expected) + ")");                                  \
        }                                                                                 \
    } while (0)

#define CHECK_NEAR(actual, expected, eps)                                                 \
    do {                                                                                  \
        ++g_checks;                                                                       \
        const double _actual = static_cast<double>(actual);                               \
        const double _expected = static_cast<double>(expected);                           \
        const double _eps = static_cast<double>(eps);                                     \
        if (!(std::fabs(_actual - _expected) <= _eps)) {                                  \
            Fail(__FILE__, __LINE__,                                                      \
                 std::string(#actual " ~= " #expected " (got ") + Show(_actual) +         \
                     ", want " + Show(_expected) + ")");                                  \
        }                                                                                 \
    } while (0)

namespace {

using namespace twow_voice;
using namespace twow_voice::worker;

std::FILE* MakeTempStream(const std::vector<std::uint8_t>& bytes) {
    std::FILE* f = std::tmpfile();
    if (!f) Fail(__FILE__, __LINE__, "std::tmpfile() failed");
    if (!bytes.empty() && f) {
        const std::size_t n = std::fwrite(bytes.data(), 1, bytes.size(), f);
        if (n != bytes.size()) Fail(__FILE__, __LINE__, "fwrite to tmpfile failed");
    }
    if (f) std::rewind(f);
    return f;
}

std::vector<std::uint8_t> EncodeSingleFrame(const WorkerFrame& frame) {
    std::vector<std::uint8_t> bytes;
    const bool ok = EncodeFrame(frame, bytes);
    if (!ok) Fail(__FILE__, __LINE__, "EncodeFrame failed unexpectedly");
    return bytes;
}

std::vector<std::uint8_t> MakeHelloPayload(std::uint32_t version, std::uint8_t nonceFill) {
    ipc::LaunchHelloPayload hello;
    std::memset(&hello, 0, sizeof(hello));
    hello.protocolVersion = version;
    std::memset(hello.nonce, nonceFill, sizeof(hello.nonce));
    std::vector<std::uint8_t> payload(sizeof(hello));
    std::memcpy(payload.data(), &hello, sizeof(hello));
    return payload;
}

std::vector<std::uint8_t> MakeLaunchHelloFrame(std::uint32_t version, std::uint8_t nonceFill) {
    WorkerFrame frame;
    frame.type = ipc::FrameType::Hello;
    frame.jobId = 0;
    frame.payload = MakeHelloPayload(version, nonceFill);
    return EncodeSingleFrame(frame);
}

// ---------------------------------------------------------------------------- byte codecs

void TestByteCodecs() {
    ByteWriter w;
    w.U8(0xAB);
    w.U16(0xCDEF);
    w.U32(0x11223344u);
    w.F32(1.0f);
    w.String32("hi");

    const std::vector<std::uint8_t>& bytes = w.Bytes();
    CHECK_EQ(bytes.size(), static_cast<std::size_t>(1 + 2 + 4 + 4 + 4 + 2));
    CHECK_EQ(bytes[0], 0xAB);
    CHECK_EQ(bytes[1], 0xEF);
    CHECK_EQ(bytes[2], 0xCD);
    CHECK_EQ(bytes[3], 0x44);
    CHECK_EQ(bytes[4], 0x33);
    CHECK_EQ(bytes[5], 0x22);
    CHECK_EQ(bytes[6], 0x11);
    // 1.0f == 0x3F800000 -> little-endian 00 00 80 3F
    CHECK_EQ(bytes[7], 0x00);
    CHECK_EQ(bytes[8], 0x00);
    CHECK_EQ(bytes[9], 0x80);
    CHECK_EQ(bytes[10], 0x3F);
    CHECK_EQ(bytes[11], 0x02);
    CHECK_EQ(bytes[12], 0x00);
    CHECK_EQ(bytes[13], 0x00);
    CHECK_EQ(bytes[14], 0x00);
    CHECK_EQ(bytes[15], 'h');
    CHECK_EQ(bytes[16], 'i');

    ByteReader r(bytes.data(), bytes.size());
    std::uint8_t u8 = 0;
    std::uint16_t u16 = 0;
    std::uint32_t u32 = 0;
    float f32 = 0.0f;
    std::string s;
    std::string err;
    CHECK_TRUE(r.Ok());
    CHECK_TRUE(r.U8(u8));
    CHECK_EQ(u8, 0xAB);
    CHECK_TRUE(r.U16(u16));
    CHECK_EQ(u16, 0xCDEF);
    CHECK_TRUE(r.U32(u32));
    CHECK_EQ(u32, 0x11223344u);
    CHECK_TRUE(r.F32(f32));
    CHECK_NEAR(f32, 1.0f, 1e-7);
    CHECK_TRUE(r.String32(s, 4, "field", &err));
    CHECK_STREQ(s, "hi");
    CHECK_TRUE(r.AtEnd());
    CHECK_FALSE(r.U8(u8));
    CHECK_FALSE(r.Ok());

    // Bounds and validation inside ByteReader::String32.
    {
        std::vector<std::uint8_t> buf;
        AppendU32LE(buf, 5);
        const char* text = "abcde";
        buf.insert(buf.end(), text, text + 5);
        ByteReader br(buf.data(), buf.size());
        std::string out;
        err.clear();
        CHECK_FALSE(br.String32(out, 4, "lang", &err));
        CHECK_TRUE(err.find("exceeds maximum length") != std::string::npos);
    }
    {
        std::vector<std::uint8_t> buf;
        AppendU32LE(buf, 2);
        buf.push_back(0xFF);
        buf.push_back(0xFE);
        ByteReader br(buf.data(), buf.size());
        std::string out;
        err.clear();
        CHECK_FALSE(br.String32(out, 4, "lang", &err));
        CHECK_TRUE(err.find("not valid UTF-8") != std::string::npos);
    }
    {
        std::vector<std::uint8_t> buf;
        AppendU32LE(buf, 20);
        buf.push_back('a');
        ByteReader br(buf.data(), buf.size());
        std::string out;
        err.clear();
        CHECK_FALSE(br.String32(out, 32, "lang", &err));
        CHECK_TRUE(err.find("truncated string") != std::string::npos);
    }
    {
        std::uint8_t partial[2] = {0x34, 0x12};
        ByteReader br(partial, sizeof(partial));
        std::uint32_t v = 0;
        CHECK_FALSE(br.U32(v));
        CHECK_EQ(v, 0u);
        CHECK_FALSE(br.Ok());
        CHECK_EQ(br.Remaining(), static_cast<std::size_t>(2));
    }

    // ASCII helpers.
    CHECK_STREQ(AsciiLower("AbC123-!Z"), "abc123-!z");
    CHECK_STREQ(TrimAsciiSpaces(" \t\r\n hi there \t\n"), "hi there");
    CHECK_STREQ(TrimAsciiSpaces(""), "");
    CHECK_STREQ(TrimAsciiSpaces(" \t\r\n"), "");
}

// ---------------------------------------------------------------------------- frame codec

void TestFrameCodec() {
    static_assert(kFrameHeaderBytes == 13, "frame header must be 13 bytes");
    static_assert(sizeof(ipc::LaunchHelloPayload) == 36, "LaunchHelloPayload must be 36 bytes");
    CHECK_EQ(kFrameHeaderBytes, static_cast<std::size_t>(13));
    CHECK_EQ(ipc::kIpcMagic, 0x54575631u);

    // Round trip with payload, and exact little-endian wire layout.
    WorkerFrame in;
    in.type = ipc::FrameType::Speak;
    in.jobId = 0x12345678u;
    in.payload = {0x01, 0x02, 0x03, 0xFF};

    std::vector<std::uint8_t> encoded;
    CHECK_TRUE(EncodeFrame(in, encoded));
    CHECK_EQ(encoded.size(), static_cast<std::size_t>(13 + 4));
    // magic "TWV1" == 0x54575631 -> 31 56 57 54
    CHECK_EQ(encoded[0], 0x31);
    CHECK_EQ(encoded[1], 0x56);
    CHECK_EQ(encoded[2], 0x57);
    CHECK_EQ(encoded[3], 0x54);
    CHECK_EQ(encoded[4], static_cast<std::uint8_t>('S'));
    CHECK_EQ(encoded[5], 0x78);
    CHECK_EQ(encoded[6], 0x56);
    CHECK_EQ(encoded[7], 0x34);
    CHECK_EQ(encoded[8], 0x12);
    CHECK_EQ(encoded[9], 0x04);
    CHECK_EQ(encoded[10], 0x00);
    CHECK_EQ(encoded[11], 0x00);
    CHECK_EQ(encoded[12], 0x00);
    CHECK_EQ(encoded[13], 0x01);
    CHECK_EQ(encoded[14], 0x02);
    CHECK_EQ(encoded[15], 0x03);
    CHECK_EQ(encoded[16], 0xFF);

    ipc::FrameHeader header;
    std::memset(&header, 0, sizeof(header));
    CHECK_TRUE(DecodeFrameHeader(encoded.data(), header));
    CHECK_EQ(header.magic, ipc::kIpcMagic);
    CHECK_EQ(header.type, static_cast<std::uint8_t>('S'));
    CHECK_EQ(header.jobId, 0x12345678u);
    CHECK_EQ(header.payloadLen, 4u);

    WorkerFrame out;
    out.payload = {0xAA, 0xBB};
    CHECK_TRUE(DecodeFrameObject(encoded, out));
    CHECK_EQ(static_cast<std::uint8_t>(out.type), static_cast<std::uint8_t>('S'));
    CHECK_EQ(out.jobId, 0x12345678u);
    CHECK_TRUE(out.payload == in.payload);

    // Empty payload round trip.
    {
        WorkerFrame empty;
        empty.type = ipc::FrameType::Quit;
        empty.jobId = 7;
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeFrame(empty, bytes));
        CHECK_EQ(bytes.size(), static_cast<std::size_t>(13));
        WorkerFrame decoded;
        CHECK_TRUE(DecodeFrameObject(bytes, decoded));
        CHECK_EQ(static_cast<std::uint8_t>(decoded.type), static_cast<std::uint8_t>('Q'));
        CHECK_EQ(decoded.jobId, 7u);
        CHECK_TRUE(decoded.payload.empty());
    }

    // Encode rejects oversize payload.
    {
        WorkerFrame big;
        big.type = ipc::FrameType::AudioPcm24k;
        big.jobId = 1;
        big.payload.assign(ipc::kMaxIpcPayloadBytes + 1, 0x5A);
        std::vector<std::uint8_t> bytes;
        CHECK_FALSE(EncodeFrame(big, bytes));
    }

    // Max-size payload round trip.
    {
        WorkerFrame maxFrame;
        maxFrame.type = ipc::FrameType::AudioPcm24k;
        maxFrame.jobId = 0xDEADBEEFu;
        maxFrame.payload.assign(ipc::kMaxIpcPayloadBytes, 0xA5);
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeFrame(maxFrame, bytes));
        CHECK_EQ(bytes.size(), static_cast<std::size_t>(13) + ipc::kMaxIpcPayloadBytes);
        WorkerFrame decoded;
        CHECK_TRUE(DecodeFrameObject(bytes, decoded));
        CHECK_EQ(decoded.jobId, 0xDEADBEEFu);
        CHECK_EQ(decoded.payload.size(), static_cast<std::size_t>(ipc::kMaxIpcPayloadBytes));
    }

    // DecodeFrameObject rejections.
    {
        std::vector<std::uint8_t> shortBytes(encoded.begin(), encoded.begin() + 12);
        WorkerFrame bad;
        CHECK_FALSE(DecodeFrameObject(shortBytes, bad));
    }
    {
        std::vector<std::uint8_t> badMagic = encoded;
        badMagic[0] = 0x32;
        WorkerFrame bad;
        CHECK_FALSE(DecodeFrameObject(badMagic, bad));
    }
    {
        std::vector<std::uint8_t> truncated = encoded;
        truncated.pop_back();
        WorkerFrame bad;
        CHECK_FALSE(DecodeFrameObject(truncated, bad));
    }
    {
        std::vector<std::uint8_t> trailing = encoded;
        trailing.push_back(0x00);
        WorkerFrame bad;
        CHECK_FALSE(DecodeFrameObject(trailing, bad));
    }
    {
        // Header announces payloadLen > kMaxIpcPayloadBytes.
        std::vector<std::uint8_t> bigLen(13, 0);
        bigLen[0] = 0x31;
        bigLen[1] = 0x56;
        bigLen[2] = 0x57;
        bigLen[3] = 0x54;
        bigLen[4] = 'A';
        AppendU32LE(bigLen, ipc::kMaxIpcPayloadBytes + 1);
        WorkerFrame bad;
        CHECK_FALSE(DecodeFrameObject(bigLen, bad));
    }
    {
        std::vector<std::uint8_t> bigLen;
        bigLen.push_back(0x31);
        bigLen.push_back(0x56);
        bigLen.push_back(0x57);
        bigLen.push_back(0x54);
        bigLen.push_back('A');
        AppendU32LE(bigLen, 0u);
        AppendU32LE(bigLen, ipc::kMaxIpcPayloadBytes + 1);
        ipc::FrameHeader badHeader;
        std::memset(&badHeader, 0, sizeof(badHeader));
        CHECK_FALSE(DecodeFrameHeader(bigLen.data(), badHeader));
    }

    // EndOfJob payload codec.
    const ipc::JobEndStatus statuses[] = {
        ipc::JobEndStatus::Ok,
        ipc::JobEndStatus::Cancelled,
        ipc::JobEndStatus::Expired,
        ipc::JobEndStatus::Error,
        ipc::JobEndStatus::PcmCapExceeded,
    };
    for (std::size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); ++i) {
        const std::vector<std::uint8_t> endPayload = EncodeEndPayload(statuses[i]);
        CHECK_EQ(endPayload.size(), static_cast<std::size_t>(1));
        CHECK_EQ(endPayload[0], static_cast<std::uint8_t>(i));
        ipc::JobEndStatus decoded = ipc::JobEndStatus::Ok;
        CHECK_TRUE(DecodeEndPayload(endPayload, decoded));
        CHECK_TRUE(decoded == statuses[i]);
    }
    {
        ipc::JobEndStatus decoded = ipc::JobEndStatus::Ok;
        const std::vector<std::uint8_t> empty;
        CHECK_FALSE(DecodeEndPayload(empty, decoded));
        const std::vector<std::uint8_t> two(2, 0);
        CHECK_FALSE(DecodeEndPayload(two, decoded));
        const std::vector<std::uint8_t> badHigh(1, 5);
        CHECK_FALSE(DecodeEndPayload(badHigh, decoded));
        const std::vector<std::uint8_t> badMax(1, 0xFF);
        CHECK_FALSE(DecodeEndPayload(badMax, decoded));
    }

    // PipeFrameSink + ReadFrame streaming.
    {
        std::FILE* f = std::tmpfile();
        CHECK_TRUE(f != nullptr);
        if (f) {
            PipeFrameSink sink(f);
            CHECK_TRUE(sink.Healthy());

            WorkerFrame ready;
            ready.type = ipc::FrameType::Ready;
            ready.jobId = 0;
            ready.payload = {1, 0, 0, 0, 0x04, 0, 0, 0};
            CHECK_TRUE(sink.Emit(ready));

            WorkerFrame end;
            end.type = ipc::FrameType::EndOfJob;
            end.jobId = 42;
            end.payload = EncodeEndPayload(ipc::JobEndStatus::Ok);
            CHECK_TRUE(sink.Emit(end));
            CHECK_TRUE(sink.Healthy());

            std::rewind(f);
            WorkerFrame got;
            bool eof = true;
            std::string err = "sentinel";
            CHECK_TRUE(ReadFrame(f, got, eof, err));
            CHECK_FALSE(eof);
            CHECK_TRUE(err.empty());
            CHECK_EQ(static_cast<std::uint8_t>(got.type), static_cast<std::uint8_t>('R'));
            CHECK_EQ(got.jobId, 0u);
            CHECK_TRUE(got.payload == ready.payload);

            CHECK_TRUE(ReadFrame(f, got, eof, err));
            CHECK_FALSE(eof);
            CHECK_EQ(static_cast<std::uint8_t>(got.type), static_cast<std::uint8_t>('E'));
            CHECK_EQ(got.jobId, 42u);
            CHECK_EQ(got.payload.size(), static_cast<std::size_t>(1));
            CHECK_EQ(got.payload[0], 0);

            CHECK_FALSE(ReadFrame(f, got, eof, err));
            CHECK_TRUE(eof);
            CHECK_TRUE(err.empty());

            // Emitting an unencodable frame marks the sink unhealthy.
            WorkerFrame oversize;
            oversize.type = ipc::FrameType::AudioPcm24k;
            oversize.payload.assign(ipc::kMaxIpcPayloadBytes + 1, 0);
            CHECK_FALSE(sink.Emit(oversize));
            CHECK_FALSE(sink.Healthy());
            CHECK_FALSE(sink.Emit(ready));
            std::fclose(f);
        }
    }

    // ReadFrame framing errors.
    {
        WorkerFrame got;
        bool eof = false;
        std::string err;
        CHECK_FALSE(ReadFrame(nullptr, got, eof, err));
        CHECK_FALSE(eof);
        CHECK_TRUE(err.find("null") != std::string::npos);
    }
    {
        const std::vector<std::uint8_t> partial(5, 0x00);
        std::FILE* f = MakeTempStream(partial);
        if (f) {
            WorkerFrame got;
            bool eof = false;
            std::string err;
            CHECK_FALSE(ReadFrame(f, got, eof, err));
            CHECK_FALSE(eof);
            CHECK_TRUE(err.find("truncated frame header") != std::string::npos);
            std::fclose(f);
        }
    }
    {
        // Valid header claiming 4 payload bytes, but only 2 bytes follow.
        WorkerFrame frame;
        frame.type = ipc::FrameType::Fatal;
        frame.jobId = 3;
        frame.payload = {1, 2, 3, 4};
        std::vector<std::uint8_t> bytes = EncodeSingleFrame(frame);
        bytes.resize(bytes.size() - 2);
        std::FILE* f = MakeTempStream(bytes);
        if (f) {
            WorkerFrame got;
            bool eof = false;
            std::string err;
            CHECK_FALSE(ReadFrame(f, got, eof, err));
            CHECK_FALSE(eof);
            CHECK_TRUE(err.find("truncated frame payload") != std::string::npos);
            std::fclose(f);
        }
    }
    {
        const std::vector<std::uint8_t> garbage(13, 0xAB);
        std::FILE* f = MakeTempStream(garbage);
        if (f) {
            WorkerFrame got;
            bool eof = false;
            std::string err;
            CHECK_FALSE(ReadFrame(f, got, eof, err));
            CHECK_FALSE(eof);
            CHECK_TRUE(err.find("invalid frame magic") != std::string::npos);
            std::fclose(f);
        }
    }
    {
        // Clean EOF on empty stream.
        std::FILE* f = MakeTempStream(std::vector<std::uint8_t>());
        if (f) {
            WorkerFrame got;
            bool eof = false;
            std::string err = "sentinel";
            CHECK_FALSE(ReadFrame(f, got, eof, err));
            CHECK_TRUE(eof);
            CHECK_TRUE(err.empty());
            std::fclose(f);
        }
    }

    // EncodeErrorMessage behavior.
    {
        const std::vector<std::uint8_t> okMsg = EncodeErrorMessage("model missing");
        CHECK_STREQ(std::string(okMsg.begin(), okMsg.end()), "model missing");
    }
    {
        const std::vector<std::uint8_t> ctrl = EncodeErrorMessage("a\x01" "b\nc\x7F" "d");
        CHECK_STREQ(std::string(ctrl.begin(), ctrl.end()), "a b c d");
    }
    {
        const std::vector<std::uint8_t> bad = EncodeErrorMessage("bad \xFF\xFE");
        CHECK_STREQ(std::string(bad.begin(), bad.end()), "error (non-UTF-8 reason suppressed)");
    }
    {
        const std::string longMsg(2000, 'x');
        const std::vector<std::uint8_t> truncated = EncodeErrorMessage(longMsg);
        CHECK_EQ(truncated.size(), kMaxReasonBytes);
        CHECK_EQ(truncated[0], static_cast<std::uint8_t>('x'));
    }
}

// ---------------------------------------------------------------------------- launch Hello

void TestLaunchHello() {
    CHECK_TRUE(LaunchNonceIsNonZero(MakeHelloPayload(1, 0x01).data() + 4, ipc::kLaunchNonceBytes));
    {
        const std::uint8_t zeros[ipc::kLaunchNonceBytes] = {0};
        CHECK_FALSE(LaunchNonceIsNonZero(nullptr, ipc::kLaunchNonceBytes));
        CHECK_FALSE(LaunchNonceIsNonZero(zeros, ipc::kLaunchNonceBytes));
        std::uint8_t lastOnly[ipc::kLaunchNonceBytes] = {0};
        lastOnly[ipc::kLaunchNonceBytes - 1] = 0x01;
        CHECK_TRUE(LaunchNonceIsNonZero(lastOnly, ipc::kLaunchNonceBytes));
    }

    // Valid Hello.
    {
        std::vector<std::uint8_t> payload = MakeHelloPayload(1, 0x5A);
        WorkerFrame frame;
        frame.type = ipc::FrameType::Hello;
        frame.jobId = 0;
        frame.payload = payload;
        std::uint8_t nonce[ipc::kLaunchNonceBytes];
        std::memset(nonce, 0, sizeof(nonce));
        std::string err = "sentinel";
        CHECK_TRUE(ValidateLaunchHello(frame, nonce, err));
        CHECK_TRUE(err.empty());
        for (std::size_t i = 0; i < ipc::kLaunchNonceBytes; ++i) {
            CHECK_EQ(nonce[i], 0x5A);
        }
        // nullptr nonceOut is permitted.
        CHECK_TRUE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_TRUE(err.empty());
    }

    // Single non-zero nonce byte at the tail is accepted.
    {
        ipc::LaunchHelloPayload hello;
        std::memset(&hello, 0, sizeof(hello));
        hello.protocolVersion = 1;
        hello.nonce[ipc::kLaunchNonceBytes - 1] = 0x42;
        WorkerFrame frame;
        frame.type = ipc::FrameType::Hello;
        frame.jobId = 0;
        frame.payload.assign(reinterpret_cast<const std::uint8_t*>(&hello),
                             reinterpret_cast<const std::uint8_t*>(&hello) + sizeof(hello));
        std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
        std::string err;
        CHECK_TRUE(ValidateLaunchHello(frame, nonce, err));
        CHECK_EQ(nonce[ipc::kLaunchNonceBytes - 1], 0x42);
        CHECK_EQ(nonce[0], 0);
    }

    // Wrong frame types.
    {
        WorkerFrame frame;
        frame.jobId = 0;
        frame.payload = MakeHelloPayload(1, 0x5A);
        std::string err;
        std::uint8_t nonce[ipc::kLaunchNonceBytes];

        frame.type = ipc::FrameType::Ready;
        CHECK_FALSE(ValidateLaunchHello(frame, nonce, err));
        CHECK_STREQ(err, "expected Hello as the first worker frame");

        frame.type = ipc::FrameType::Fatal;
        CHECK_FALSE(ValidateLaunchHello(frame, nonce, err));
        CHECK_STREQ(err, "expected Hello as the first worker frame");

        frame.type = ipc::FrameType::Quit;
        CHECK_FALSE(ValidateLaunchHello(frame, nonce, err));
        CHECK_STREQ(err, "expected Hello as the first worker frame");
    }

    // Non-zero jobId.
    {
        WorkerFrame frame;
        frame.type = ipc::FrameType::Hello;
        frame.jobId = 1;
        frame.payload = MakeHelloPayload(1, 0x5A);
        std::string err;
        CHECK_FALSE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_STREQ(err, "Hello frame jobId must be 0");
    }

    // Bad payload sizes.
    {
        WorkerFrame frame;
        frame.type = ipc::FrameType::Hello;
        frame.jobId = 0;
        frame.payload = MakeHelloPayload(1, 0x5A);
        frame.payload.pop_back();
        std::string err;
        CHECK_FALSE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_STREQ(err, "Hello payload must be 36 bytes");

        frame.payload = MakeHelloPayload(1, 0x5A);
        frame.payload.push_back(0);
        CHECK_FALSE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_STREQ(err, "Hello payload must be 36 bytes");

        frame.payload.clear();
        CHECK_FALSE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_STREQ(err, "Hello payload must be 36 bytes");
    }

    // Protocol version mismatch.
    {
        WorkerFrame frame;
        frame.type = ipc::FrameType::Hello;
        frame.jobId = 0;
        std::string err;
        frame.payload = MakeHelloPayload(0, 0x5A);
        CHECK_FALSE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_STREQ(err, "unsupported Hello protocol version");
        frame.payload = MakeHelloPayload(2, 0x5A);
        CHECK_FALSE(ValidateLaunchHello(frame, nullptr, err));
        CHECK_STREQ(err, "unsupported Hello protocol version");
    }

    // All-zero nonce.
    {
        WorkerFrame frame;
        frame.type = ipc::FrameType::Hello;
        frame.jobId = 0;
        frame.payload = MakeHelloPayload(1, 0x00);
        std::uint8_t nonce[ipc::kLaunchNonceBytes];
        std::memset(nonce, 0xCC, sizeof(nonce));
        std::string err;
        CHECK_FALSE(ValidateLaunchHello(frame, nonce, err));
        CHECK_STREQ(err, "Hello launch nonce must not be all zero");
        // nonceOut is untouched on failure.
        CHECK_EQ(nonce[0], 0xCC);
    }

    // ReadAndValidateLaunchHello over a stream.
    {
        std::vector<std::uint8_t> bytes = MakeLaunchHelloFrame(1, 0x33);
        std::FILE* f = MakeTempStream(bytes);
        if (f) {
            std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
            std::string err;
            bool eof = true;
            CHECK_TRUE(ReadAndValidateLaunchHello(f, nonce, err, &eof));
            CHECK_FALSE(eof);
            CHECK_TRUE(err.empty());
            CHECK_EQ(nonce[0], 0x33);
            CHECK_EQ(nonce[ipc::kLaunchNonceBytes - 1], 0x33);
            std::fclose(f);
        }
    }
    {
        // Empty stdin: clean EOF with explicit error.
        std::FILE* f = MakeTempStream(std::vector<std::uint8_t>());
        if (f) {
            std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
            std::string err;
            bool eof = false;
            CHECK_FALSE(ReadAndValidateLaunchHello(f, nonce, err, &eof));
            CHECK_TRUE(eof);
            CHECK_STREQ(err, "missing mandatory Hello frame (stdin closed)");
            // eofOut is optional.
            std::string err2;
            std::FILE* f2 = MakeTempStream(std::vector<std::uint8_t>());
            if (f2) {
                CHECK_FALSE(ReadAndValidateLaunchHello(f2, nonce, err2, nullptr));
                CHECK_STREQ(err2, "missing mandatory Hello frame (stdin closed)");
                std::fclose(f2);
            }
            std::fclose(f);
        }
    }
    {
        // Truncated first frame is a framing error, not EOF.
        std::vector<std::uint8_t> bytes = MakeLaunchHelloFrame(1, 0x33);
        bytes.resize(bytes.size() - 3);
        std::FILE* f = MakeTempStream(bytes);
        if (f) {
            std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
            std::string err;
            bool eof = true;
            CHECK_FALSE(ReadAndValidateLaunchHello(f, nonce, err, &eof));
            CHECK_FALSE(eof);
            CHECK_FALSE(err.empty());
            std::fclose(f);
        }
    }
    {
        // Valid frame that is not Hello.
        WorkerFrame frame;
        frame.type = ipc::FrameType::Quit;
        frame.jobId = 0;
        const std::vector<std::uint8_t> bytes = EncodeSingleFrame(frame);
        std::FILE* f = MakeTempStream(bytes);
        if (f) {
            std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
            std::string err;
            bool eof = true;
            CHECK_FALSE(ReadAndValidateLaunchHello(f, nonce, err, &eof));
            CHECK_FALSE(eof);
            CHECK_STREQ(err, "expected Hello as the first worker frame");
            std::fclose(f);
        }
    }
}

// ---------------------------------------------------------------------------- Speak codec

void TestSpeakCodec() {
    {
        SpeakPayload defaults;
        CHECK_EQ(defaults.version, kWorkerPayloadVersion);
        CHECK_EQ(defaults.flags, 0);
        CHECK_NEAR(defaults.speed, 1.0f, 1e-7);
        CHECK_EQ(defaults.expiryMs, twow_voice::kDefaultUtteranceExpiryMs);
        CHECK_STREQ(defaults.lang, "en");
        CHECK_STREQ(defaults.refPath, "");
        CHECK_EQ(defaults.sex, kSpeakSexUnspecified);
        CHECK_STREQ(defaults.race, "");
        CHECK_STREQ(defaults.speakerName, "");
        CHECK_STREQ(defaults.voiceKey, "");
        CHECK_STREQ(defaults.text, "");
    }

    // Full round trip.
    SpeakPayload p;
    p.version = kWorkerPayloadVersion;
    p.flags = static_cast<std::uint16_t>(kSpeakFlagNonPiiCacheEligible | kSpeakFlagNoCache);
    p.speed = 1.25f;
    p.expiryMs = 42000;
    p.lang = "fr-CA";
    p.refPath = "voices/human/female_01.mp3";
    p.sex = kSpeakSexFemale;
    p.race = "human";
    p.speakerName = "Captain Aldric";
    p.voiceKey = "r1_f_s0:v2";
    p.text = "For the Alliance! \xE2\x9A\x94";

    std::vector<std::uint8_t> encoded;
    std::string err;
    CHECK_TRUE(EncodeSpeakPayload(p, encoded, &err));
    CHECK_TRUE(err.empty());

    // Fixed header wire layout.
    CHECK_EQ(encoded[0], 0x01);
    CHECK_EQ(encoded[1], 0x00);
    CHECK_EQ(encoded[2], 0x03);
    CHECK_EQ(encoded[3], 0x00);
    // 1.25f == 0x3FA00000 -> 00 00 A0 3F
    CHECK_EQ(encoded[4], 0x00);
    CHECK_EQ(encoded[5], 0x00);
    CHECK_EQ(encoded[6], 0xA0);
    CHECK_EQ(encoded[7], 0x3F);
    // 42000 == 0x0000A410 -> 10 A4 00 00
    CHECK_EQ(encoded[8], 0x10);
    CHECK_EQ(encoded[9], 0xA4);
    CHECK_EQ(encoded[10], 0x00);
    CHECK_EQ(encoded[11], 0x00);
    // lang length 5 "fr-CA"
    CHECK_EQ(encoded[12], 0x05);
    CHECK_EQ(encoded[13], 0x00);
    CHECK_EQ(encoded[14], 0x00);
    CHECK_EQ(encoded[15], 0x00);
    CHECK_EQ(encoded[16], 'f');
    CHECK_EQ(encoded[17], 'r');
    CHECK_EQ(encoded[18], '-');
    CHECK_EQ(encoded[19], 'C');
    CHECK_EQ(encoded[20], 'A');

    SpeakPayload decoded;
    err.clear();
    CHECK_TRUE(DecodeSpeakPayload(encoded.data(), encoded.size(), decoded, &err));
    CHECK_TRUE(err.empty());
    CHECK_EQ(decoded.version, kWorkerPayloadVersion);
    CHECK_EQ(decoded.flags, p.flags);
    CHECK_NEAR(decoded.speed, 1.25f, 1e-6);
    CHECK_EQ(decoded.expiryMs, 42000u);
    CHECK_STREQ(decoded.lang, "fr-CA");
    CHECK_STREQ(decoded.refPath, "voices/human/female_01.mp3");
    CHECK_EQ(decoded.sex, kSpeakSexFemale);
    CHECK_STREQ(decoded.race, "human");
    CHECK_STREQ(decoded.speakerName, "Captain Aldric");
    CHECK_STREQ(decoded.voiceKey, "r1_f_s0:v2");
    CHECK_STREQ(decoded.text, "For the Alliance! \xE2\x9A\x94");

    // Optional fields empty, negative speed / large expiry still round-trip.
    {
        SpeakPayload minimal;
        minimal.text = "hi";
        minimal.speed = 0.5f;
        minimal.sex = kSpeakSexMale;
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeSpeakPayload(minimal, bytes, nullptr));
        SpeakPayload back;
        CHECK_TRUE(DecodeSpeakPayload(bytes.data(), bytes.size(), back, nullptr));
        CHECK_STREQ(back.refPath, "");
        CHECK_STREQ(back.race, "");
        CHECK_STREQ(back.speakerName, "");
        CHECK_STREQ(back.voiceKey, "");
        CHECK_STREQ(back.text, "hi");
        CHECK_NEAR(back.speed, 0.5f, 1e-6);
        CHECK_EQ(back.sex, kSpeakSexMale);
    }

    // Encode validation failures.
    {
        std::vector<std::uint8_t> bytes;
        std::string e;
        SpeakPayload bad = p;

        bad = p;
        bad.version = 2;
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.flags = static_cast<std::uint16_t>(kSpeakFlagKnownMask | 0x0004);
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.speed = std::numeric_limits<float>::quiet_NaN();
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.speed = std::numeric_limits<float>::infinity();
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.speed = -std::numeric_limits<float>::infinity();
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.sex = 3;
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.lang = std::string(17, 'a');
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.refPath = std::string(261, 'a');
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.race = std::string(33, 'a');
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.speakerName = std::string(65, 'a');
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.voiceKey = std::string(65, 'a');
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.text = std::string(1001, 'a');
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.text = "bad \xFF";
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.lang = "\xC0\xAF";
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.refPath = "voices/\xED\xA0\x80.mp3";
        e.clear();
        CHECK_FALSE(EncodeSpeakPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        // Boundary sizes are accepted.
        SpeakPayload edge;
        edge.lang = std::string(16, 'l');
        edge.refPath = std::string(260, 'p');
        edge.race = std::string(32, 'r');
        edge.speakerName = std::string(64, 'n');
        edge.voiceKey = std::string(64, 'v');
        edge.text = std::string(1000, 't');
        e.clear();
        CHECK_TRUE(EncodeSpeakPayload(edge, bytes, &e));
        CHECK_TRUE(e.empty());
        SpeakPayload edgeBack;
        CHECK_TRUE(DecodeSpeakPayload(bytes.data(), bytes.size(), edgeBack, nullptr));
        CHECK_EQ(edgeBack.lang.size(), static_cast<std::size_t>(16));
        CHECK_EQ(edgeBack.refPath.size(), static_cast<std::size_t>(260));
        CHECK_EQ(edgeBack.text.size(), static_cast<std::size_t>(1000));
    }

    // Decode validation failures.
    {
        SpeakPayload bad;
        std::string e;
        const std::uint8_t dummy = 0;

        e = "sentinel";
        CHECK_FALSE(DecodeSpeakPayload(nullptr, encoded.size(), bad, &e));
        CHECK_STREQ(e, "missing speak payload");

        const std::uint8_t* ptr = encoded.data();
        for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
            CHECK_FALSE(DecodeSpeakPayload(ptr, cut, bad, nullptr));
        }
        CHECK_FALSE(DecodeSpeakPayload(&dummy, 0, bad, nullptr));

        std::vector<std::uint8_t> trailing = encoded;
        trailing.push_back(0x00);
        CHECK_FALSE(DecodeSpeakPayload(trailing.data(), trailing.size(), bad, &e));
        CHECK_TRUE(e.find("trailing bytes") != std::string::npos);

        std::vector<std::uint8_t> badVersion = encoded;
        badVersion[0] = 2;
        CHECK_FALSE(DecodeSpeakPayload(badVersion.data(), badVersion.size(), bad, &e));

        std::vector<std::uint8_t> badFlags = encoded;
        badFlags[2] = static_cast<std::uint8_t>(badFlags[2] | 0x04);
        CHECK_FALSE(DecodeSpeakPayload(badFlags.data(), badFlags.size(), bad, &e));

        std::vector<std::uint8_t> nanSpeed = encoded;
        nanSpeed[4] = 0x00;
        nanSpeed[5] = 0x00;
        nanSpeed[6] = 0xC0;
        nanSpeed[7] = 0x7F;
        CHECK_FALSE(DecodeSpeakPayload(nanSpeed.data(), nanSpeed.size(), bad, &e));

        // sex offset = fixed header (12) + lang String32 (4+5) + refPath String32 (4+len).
        const std::size_t sexOffset =
            12 + 4 + p.lang.size() + 4 + p.refPath.size();
        std::vector<std::uint8_t> badSex = encoded;
        badSex[sexOffset] = 3;
        CHECK_FALSE(DecodeSpeakPayload(badSex.data(), badSex.size(), bad, &e));
        CHECK_TRUE(e.find("sex") != std::string::npos);

        // WorkerIpc.hpp reads the 3 reserved bytes into one variable and checks the last one.
        std::vector<std::uint8_t> badReserved = encoded;
        badReserved[sexOffset + 3] = 1;
        e.clear();
        CHECK_FALSE(DecodeSpeakPayload(badReserved.data(), badReserved.size(), bad, &e));
        CHECK_TRUE(e.find("reserved") != std::string::npos);

        // Oversized lang length field (17 > 16).
        std::vector<std::uint8_t> oversizedLang = encoded;
        oversizedLang[12] = 17;
        e.clear();
        CHECK_FALSE(DecodeSpeakPayload(oversizedLang.data(), oversizedLang.size(), bad, &e));
        CHECK_TRUE(e.find("exceeds maximum length") != std::string::npos);
    }
    {
        // Invalid UTF-8 and truncated string bytes.
        SpeakPayload simple;
        simple.lang = "en";
        simple.refPath = "a.mp3";
        simple.text = "abc";
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeSpeakPayload(simple, bytes, nullptr));

        std::vector<std::uint8_t> invalidUtf8 = bytes;
        invalidUtf8.back() = 0xFF;
        SpeakPayload bad;
        std::string e;
        e.clear();
        CHECK_FALSE(DecodeSpeakPayload(invalidUtf8.data(), invalidUtf8.size(), bad, &e));
        CHECK_TRUE(e.find("not valid UTF-8") != std::string::npos);

        // text length claims more bytes than remain.
        const std::size_t textLenOffset = bytes.size() - 3 - 4;
        std::vector<std::uint8_t> shortText = bytes;
        shortText[textLenOffset] = 20;
        e.clear();
        CHECK_FALSE(DecodeSpeakPayload(shortText.data(), shortText.size(), bad, &e));
        CHECK_TRUE(e.find("truncated string") != std::string::npos);

        // Drop bytes from the last string entirely.
        std::vector<std::uint8_t> cut = bytes;
        cut.resize(cut.size() - 2);
        e.clear();
        CHECK_FALSE(DecodeSpeakPayload(cut.data(), cut.size(), bad, &e));
    }
}

// ---------------------------------------------------------------------------- SttStart codec

void TestSttStartCodec() {
    {
        SttStartPayload defaults;
        CHECK_EQ(defaults.version, kWorkerPayloadVersion);
        CHECK_EQ(defaults.flags, 0);
        CHECK_EQ(defaults.sampleRate, twow_voice::kSttSampleRateHz);
        CHECK_NEAR(defaults.maxSeconds, static_cast<float>(twow_voice::kMaxUtteranceSeconds), 1e-6);
        CHECK_STREQ(defaults.lang, "en");

        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeSttStartPayload(defaults, bytes, nullptr));
        SttStartPayload back;
        CHECK_TRUE(DecodeSttStartPayload(bytes.data(), bytes.size(), back, nullptr));
        CHECK_EQ(back.version, kWorkerPayloadVersion);
        CHECK_EQ(back.flags, 0);
        CHECK_EQ(back.sampleRate, twow_voice::kSttSampleRateHz);
        CHECK_NEAR(back.maxSeconds, 20.0f, 1e-6);
        CHECK_STREQ(back.lang, "en");
    }

    SttStartPayload p;
    p.version = kWorkerPayloadVersion;
    p.flags = kSttStartFlagAllowAutoDetect;
    p.sampleRate = twow_voice::kSttSampleRateHz;
    p.maxSeconds = 12.5f;
    p.lang = "de-DE";

    std::vector<std::uint8_t> encoded;
    std::string err;
    CHECK_TRUE(EncodeSttStartPayload(p, encoded, &err));
    CHECK_TRUE(err.empty());
    CHECK_EQ(encoded.size(), static_cast<std::size_t>(2 + 2 + 4 + 4 + 4 + 5));
    CHECK_EQ(encoded[0], 0x01);
    CHECK_EQ(encoded[1], 0x00);
    CHECK_EQ(encoded[2], 0x01);
    CHECK_EQ(encoded[3], 0x00);
    // 16000 == 0x00003E80 -> 80 3E 00 00
    CHECK_EQ(encoded[4], 0x80);
    CHECK_EQ(encoded[5], 0x3E);
    CHECK_EQ(encoded[6], 0x00);
    CHECK_EQ(encoded[7], 0x00);
    // 12.5f == 0x41480000 -> 00 00 48 41
    CHECK_EQ(encoded[8], 0x00);
    CHECK_EQ(encoded[9], 0x00);
    CHECK_EQ(encoded[10], 0x48);
    CHECK_EQ(encoded[11], 0x41);
    CHECK_EQ(encoded[12], 0x05);
    CHECK_EQ(encoded[16], 'd');
    CHECK_EQ(encoded[17], 'e');
    CHECK_EQ(encoded[18], '-');
    CHECK_EQ(encoded[19], 'D');
    CHECK_EQ(encoded[20], 'E');

    SttStartPayload decoded;
    err.clear();
    CHECK_TRUE(DecodeSttStartPayload(encoded.data(), encoded.size(), decoded, &err));
    CHECK_TRUE(err.empty());
    CHECK_EQ(decoded.version, kWorkerPayloadVersion);
    CHECK_EQ(decoded.flags, kSttStartFlagAllowAutoDetect);
    CHECK_EQ(decoded.sampleRate, twow_voice::kSttSampleRateHz);
    CHECK_NEAR(decoded.maxSeconds, 12.5f, 1e-6);
    CHECK_STREQ(decoded.lang, "de-DE");

    // Encode validation failures.
    {
        std::vector<std::uint8_t> bytes;
        std::string e;
        SttStartPayload bad = p;

        bad = p;
        bad.version = 2;
        CHECK_FALSE(EncodeSttStartPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.lang = std::string(17, 'a');
        e.clear();
        CHECK_FALSE(EncodeSttStartPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.lang = "\xFF";
        e.clear();
        CHECK_FALSE(EncodeSttStartPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.maxSeconds = std::numeric_limits<float>::quiet_NaN();
        e.clear();
        CHECK_FALSE(EncodeSttStartPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.maxSeconds = std::numeric_limits<float>::infinity();
        e.clear();
        CHECK_FALSE(EncodeSttStartPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.lang = std::string(16, 'l');
        e.clear();
        CHECK_TRUE(EncodeSttStartPayload(bad, bytes, &e));
        CHECK_TRUE(e.empty());
    }

    // Decode validation failures.
    {
        SttStartPayload bad;
        std::string e;
        const std::uint8_t dummy = 0;

        e = "sentinel";
        CHECK_FALSE(DecodeSttStartPayload(nullptr, encoded.size(), bad, &e));
        CHECK_STREQ(e, "missing stt start payload");

        const std::uint8_t* ptr = encoded.data();
        for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
            CHECK_FALSE(DecodeSttStartPayload(ptr, cut, bad, nullptr));
        }
        CHECK_FALSE(DecodeSttStartPayload(&dummy, 0, bad, nullptr));

        std::vector<std::uint8_t> trailing = encoded;
        trailing.push_back(0x00);
        e.clear();
        CHECK_FALSE(DecodeSttStartPayload(trailing.data(), trailing.size(), bad, &e));
        CHECK_TRUE(e.find("trailing bytes") != std::string::npos);

        std::vector<std::uint8_t> badVersion = encoded;
        badVersion[0] = 2;
        CHECK_FALSE(DecodeSttStartPayload(badVersion.data(), badVersion.size(), bad, &e));

        std::vector<std::uint8_t> badFlags = encoded;
        badFlags[2] = static_cast<std::uint8_t>(badFlags[2] | 0x02);
        e.clear();
        CHECK_FALSE(DecodeSttStartPayload(badFlags.data(), badFlags.size(), bad, &e));
        CHECK_TRUE(e.find("flags") != std::string::npos);

        std::vector<std::uint8_t> nanSeconds = encoded;
        nanSeconds[8] = 0x00;
        nanSeconds[9] = 0x00;
        nanSeconds[10] = 0xC0;
        nanSeconds[11] = 0x7F;
        e.clear();
        CHECK_FALSE(DecodeSttStartPayload(nanSeconds.data(), nanSeconds.size(), bad, &e));
        CHECK_TRUE(e.find("finite") != std::string::npos);

        std::vector<std::uint8_t> oversizedLang = encoded;
        oversizedLang[12] = 17;
        e.clear();
        CHECK_FALSE(DecodeSttStartPayload(oversizedLang.data(), oversizedLang.size(), bad, &e));
        CHECK_TRUE(e.find("exceeds maximum length") != std::string::npos);

        std::vector<std::uint8_t> invalidLang = encoded;
        invalidLang[16] = 0xFF;
        e.clear();
        CHECK_FALSE(DecodeSttStartPayload(invalidLang.data(), invalidLang.size(), bad, &e));
        CHECK_TRUE(e.find("not valid UTF-8") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------- SttResult codec

void TestSttResultCodec() {
    CHECK_EQ(kSttResultFlagLowConfidence, 0x01);
    CHECK_EQ(kSttResultFlagNoSpeech, 0x02);
    CHECK_EQ(kSttResultFlagTruncated, 0x04);
    CHECK_EQ(kSttResultFlagTaintedByPlayback, 0x08);
    CHECK_EQ(kSttResultFlagKnownMask, 0x0F);

    SttResultPayload p;
    p.version = kWorkerPayloadVersion;
    p.flags = static_cast<std::uint8_t>(kSttResultFlagLowConfidence |
                                        kSttResultFlagTruncated |
                                        kSttResultFlagTaintedByPlayback);
    p.confidence = 0.75f;
    p.lang = "en-US";
    p.text = "Hello there, champion.";

    std::vector<std::uint8_t> encoded;
    std::string err;
    CHECK_TRUE(EncodeSttResultPayload(p, encoded, &err));
    CHECK_TRUE(err.empty());
    CHECK_EQ(encoded[0], 0x01);
    CHECK_EQ(encoded[1], 0x00);
    CHECK_EQ(encoded[2], 0x0D);
    CHECK_EQ(encoded[3], 0x00);
    // 0.75f == 0x3F400000 -> 00 00 40 3F
    CHECK_EQ(encoded[4], 0x00);
    CHECK_EQ(encoded[5], 0x00);
    CHECK_EQ(encoded[6], 0x40);
    CHECK_EQ(encoded[7], 0x3F);
    CHECK_EQ(encoded[8], 0x05);
    CHECK_EQ(encoded[9], 0x00);
    CHECK_EQ(encoded[10], 0x00);
    CHECK_EQ(encoded[11], 0x00);
    CHECK_EQ(encoded[12], 'e');
    CHECK_EQ(encoded[13], 'n');
    CHECK_EQ(encoded[14], '-');
    CHECK_EQ(encoded[15], 'U');
    CHECK_EQ(encoded[16], 'S');

    SttResultPayload decoded;
    err.clear();
    CHECK_TRUE(DecodeSttResultPayload(encoded.data(), encoded.size(), decoded, &err));
    CHECK_TRUE(err.empty());
    CHECK_EQ(decoded.version, kWorkerPayloadVersion);
    CHECK_EQ(decoded.flags, p.flags);
    CHECK_NEAR(decoded.confidence, 0.75f, 1e-6);
    CHECK_STREQ(decoded.lang, "en-US");
    CHECK_STREQ(decoded.text, "Hello there, champion.");

    // Confidence clamping on encode, flags accepted combinations.
    {
        SttResultPayload high;
        high.flags = static_cast<std::uint8_t>(kSttResultFlagKnownMask);
        high.confidence = 1.5f;
        high.text = "loud";
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeSttResultPayload(high, bytes, nullptr));
        SttResultPayload back;
        CHECK_TRUE(DecodeSttResultPayload(bytes.data(), bytes.size(), back, nullptr));
        CHECK_NEAR(back.confidence, 1.0f, 1e-7);
        CHECK_EQ(back.flags, 0x0F);
        CHECK_STREQ(back.text, "loud");
    }
    {
        SttResultPayload low;
        low.confidence = -0.25f;
        low.flags = kSttResultFlagNoSpeech;
        low.text = "";
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeSttResultPayload(low, bytes, nullptr));
        SttResultPayload back;
        CHECK_TRUE(DecodeSttResultPayload(bytes.data(), bytes.size(), back, nullptr));
        CHECK_NEAR(back.confidence, 0.0f, 1e-7);
        CHECK_EQ(back.flags, kSttResultFlagNoSpeech);
        CHECK_STREQ(back.text, "");
        CHECK_STREQ(back.lang, "en");
    }

    // Encode validation failures.
    {
        std::vector<std::uint8_t> bytes;
        std::string e;
        SttResultPayload bad = p;

        bad = p;
        bad.version = 2;
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.flags = 0x10;
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.flags = 0x80;
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.flags = 0x0F;
        e.clear();
        CHECK_TRUE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_TRUE(e.empty());

        bad = p;
        bad.lang = std::string(17, 'a');
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.lang = "\xFF";
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.text = std::string(kMaxSttTranscriptBytes + 1, 'a');
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.text = "ok \xFF";
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.confidence = std::numeric_limits<float>::quiet_NaN();
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.confidence = std::numeric_limits<float>::infinity();
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());

        bad = p;
        bad.confidence = -std::numeric_limits<float>::infinity();
        e.clear();
        CHECK_FALSE(EncodeSttResultPayload(bad, bytes, &e));
        CHECK_FALSE(e.empty());
    }

    // Maximum text length round trips.
    {
        SttResultPayload maxText;
        maxText.text = std::string(kMaxSttTranscriptBytes, 'z');
        maxText.lang = std::string(16, 'l');
        maxText.confidence = 0.5f;
        std::vector<std::uint8_t> bytes;
        CHECK_TRUE(EncodeSttResultPayload(maxText, bytes, nullptr));
        CHECK_TRUE(bytes.size() <= kMaxSttControlPayloadBytes);
        SttResultPayload back;
        CHECK_TRUE(DecodeSttResultPayload(bytes.data(), bytes.size(), back, nullptr));
        CHECK_EQ(back.text.size(), kMaxSttTranscriptBytes);
        CHECK_EQ(back.lang.size(), static_cast<std::size_t>(16));
    }

    // Decode validation failures.
    {
        SttResultPayload bad;
        std::string e;
        const std::uint8_t dummy = 0;

        e = "sentinel";
        CHECK_FALSE(DecodeSttResultPayload(nullptr, encoded.size(), bad, &e));
        CHECK_STREQ(e, "missing stt result payload");

        const std::uint8_t* ptr = encoded.data();
        for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
            CHECK_FALSE(DecodeSttResultPayload(ptr, cut, bad, nullptr));
        }
        CHECK_FALSE(DecodeSttResultPayload(&dummy, 0, bad, nullptr));

        std::vector<std::uint8_t> trailing = encoded;
        trailing.push_back(0x00);
        CHECK_FALSE(DecodeSttResultPayload(trailing.data(), trailing.size(), bad, &e));
        CHECK_TRUE(e.find("trailing bytes") != std::string::npos);

        std::vector<std::uint8_t> badVersion = encoded;
        badVersion[0] = 2;
        CHECK_FALSE(DecodeSttResultPayload(badVersion.data(), badVersion.size(), bad, &e));

        std::vector<std::uint8_t> badFlags = encoded;
        badFlags[2] = 0x10;
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(badFlags.data(), badFlags.size(), bad, &e));
        CHECK_TRUE(e.find("flags") != std::string::npos);

        std::vector<std::uint8_t> badReserved = encoded;
        badReserved[3] = 1;
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(badReserved.data(), badReserved.size(), bad, &e));
        CHECK_TRUE(e.find("reserved") != std::string::npos);

        std::vector<std::uint8_t> nanConf = encoded;
        nanConf[4] = 0x00;
        nanConf[5] = 0x00;
        nanConf[6] = 0xC0;
        nanConf[7] = 0x7F;
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(nanConf.data(), nanConf.size(), bad, &e));
        CHECK_TRUE(e.find("finite") != std::string::npos);

        std::vector<std::uint8_t> oversizedLang = encoded;
        oversizedLang[8] = 17;
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(oversizedLang.data(), oversizedLang.size(), bad, &e));
        CHECK_TRUE(e.find("exceeds maximum length") != std::string::npos);

        // text length > kMaxSttTranscriptBytes (4096).
        std::vector<std::uint8_t> oversizedText = encoded;
        // text length offset = 8 (fixed header) + 4 + lang len (5) = 17.
        const std::size_t textLenOffset = 8 + 4 + p.lang.size();
        oversizedText[textLenOffset] = 0x01;
        oversizedText[textLenOffset + 1] = 0x10; // 4097 = 0x1001
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(oversizedText.data(), oversizedText.size(), bad, &e));
        CHECK_TRUE(e.find("exceeds maximum length") != std::string::npos);

        std::vector<std::uint8_t> invalidText = encoded;
        invalidText.back() = 0xFF;
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(invalidText.data(), invalidText.size(), bad, &e));
        CHECK_FALSE(e.empty());

        std::vector<std::uint8_t> truncatedText = encoded;
        truncatedText.resize(truncatedText.size() - 2);
        e.clear();
        CHECK_FALSE(DecodeSttResultPayload(truncatedText.data(), truncatedText.size(), bad, &e));
        CHECK_TRUE(e.find("truncated string") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------- text sanitizers

void TestUtf8AndTruncation() {
    CHECK_TRUE(ValidateUtf8(""));
    CHECK_TRUE(ValidateUtf8("plain ascii"));
    CHECK_TRUE(ValidateUtf8("caf\xC3\xA9"));
    CHECK_TRUE(ValidateUtf8("\xE2\x82\xAC"));
    CHECK_TRUE(ValidateUtf8("\xF0\x9F\x98\x80"));
    CHECK_TRUE(ValidateUtf8(std::string("a\0b", 3)));

    CHECK_FALSE(ValidateUtf8("\x80"));
    CHECK_FALSE(ValidateUtf8("\xC0\xAF"));             // overlong 2-byte
    CHECK_FALSE(ValidateUtf8("\xE0\x80\xAF"));         // overlong 3-byte
    CHECK_FALSE(ValidateUtf8("\xED\xA0\x80"));         // UTF-16 surrogate
    CHECK_FALSE(ValidateUtf8("\xF4\x90\x80\x80"));     // > U+10FFFF
    CHECK_FALSE(ValidateUtf8("\xFF"));
    CHECK_FALSE(ValidateUtf8("\xE2\x82"));             // truncated 3-byte
    CHECK_FALSE(ValidateUtf8("\xF0\x9F\x98"));         // truncated 4-byte
    CHECK_FALSE(ValidateUtf8("\xC3\x28"));             // bad continuation

    CHECK_STREQ(TruncateUtf8Bytes("short", 10), "short");
    CHECK_STREQ(TruncateUtf8Bytes("abcdef", 3), "abc");
    CHECK_STREQ(TruncateUtf8Bytes("abcdef", 0), "");
    CHECK_STREQ(TruncateUtf8Bytes("ab\xC3\xA9", 3), "ab");
    CHECK_STREQ(TruncateUtf8Bytes("ab\xC3\xA9", 2), "ab");
    CHECK_STREQ(TruncateUtf8Bytes("ab\xC3\xA9", 1), "a");
    CHECK_STREQ(TruncateUtf8Bytes("\xF0\x9F\x98\x80", 3), "");
    CHECK_STREQ(TruncateUtf8Bytes("\xF0\x9F\x98\x80", 4), "\xF0\x9F\x98\x80");
}

void TestTextSanitizers() {
    TestUtf8AndTruncation();

    // SanitizeSpokenText: normalization.
    {
        std::string out = "junk";
        std::string err;
        CHECK_TRUE(SanitizeSpokenText("  Hello\tworld\r\nagain  ", out, err));
        CHECK_TRUE(err.empty());
        CHECK_STREQ(out, "Hello world  again");
    }
    {
        std::string out;
        std::string err;
        CHECK_TRUE(SanitizeSpokenText("  Hello\tworld\nagain  ", out, err));
        CHECK_TRUE(err.empty());
        CHECK_STREQ(out, "Hello world again");
    }
    {
        std::string out;
        std::string err;
        CHECK_TRUE(SanitizeSpokenText("caf\xC3\xA9 \xE2\x9C\x93", out, err));
        CHECK_STREQ(out, "caf\xC3\xA9 \xE2\x9C\x93");
        CHECK_TRUE(err.empty());
    }

    // SanitizeSpokenText: rejections clear out and fill err.
    {
        const char* badInputs[] = {
            "",
            " \t\r\n ",
            "ok \xFF",
            "ok \xC0\xAF",
            "ok \xED\xA0\x80",
            "\x01",
            "a\x1F" "b",
            "a\x7F" "b",
            "ok \xC2\x85", // U+0085 C1 control
            "ok \xC2\x9F", // U+009F C1 control
        };
        for (std::size_t i = 0; i < sizeof(badInputs) / sizeof(badInputs[0]); ++i) {
            std::string out = "junk";
            std::string err;
            CHECK_FALSE(SanitizeSpokenText(badInputs[i], out, err));
            CHECK_TRUE(out.empty());
            CHECK_FALSE(err.empty());
        }
        std::string out = "junk";
        std::string err;
        CHECK_FALSE(SanitizeSpokenText(std::string("a\0b", 3), out, err));
        CHECK_TRUE(out.empty());
        CHECK_FALSE(err.empty());
    }

    // SanitizeSpokenText: truncation at bound and UTF-8 boundary.
    {
        std::string out;
        std::string err;
        CHECK_TRUE(SanitizeSpokenText(std::string(1500, 'a'), out, err));
        CHECK_EQ(out.size(), twow_voice::kMaxSpokenTextBytes);
        CHECK_STREQ(out, std::string(twow_voice::kMaxSpokenTextBytes, 'a'));
        CHECK_TRUE(ValidateUtf8(out));
    }
    {
        std::string raw(999, 'a');
        raw += "\xE2\x82\xAC"; // euro sign, 3 bytes -> 1002 total
        std::string out;
        std::string err;
        CHECK_TRUE(SanitizeSpokenText(raw, out, err));
        CHECK_EQ(out.size(), static_cast<std::size_t>(999));
        CHECK_STREQ(out, std::string(999, 'a'));
        CHECK_TRUE(ValidateUtf8(out));
    }
    {
        // Trailing space exposed by truncation is trimmed.
        std::string raw(999, 'x');
        raw += " ";
        raw += std::string(600, 'y');
        std::string out;
        std::string err;
        CHECK_TRUE(SanitizeSpokenText(raw, out, err));
        CHECK_EQ(out.size(), static_cast<std::size_t>(999));
        CHECK_STREQ(out, std::string(999, 'x'));
    }
    {
        // Exactly at the bound is not truncated.
        std::string raw(twow_voice::kMaxSpokenTextBytes, 'q');
        std::string out;
        std::string err;
        CHECK_TRUE(SanitizeSpokenText(raw, out, err));
        CHECK_EQ(out.size(), twow_voice::kMaxSpokenTextBytes);
        CHECK_STREQ(out, raw);
    }

    // SanitizeTranscriptText: normalization and control-to-space behavior.
    {
        std::string out = "junk";
        bool truncated = true;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText(" hello\tworld\nagain ", out, truncated, err));
        CHECK_STREQ(out, "hello world again");
        CHECK_FALSE(truncated);
        CHECK_TRUE(err.empty());
    }
    {
        std::string out;
        bool truncated = true;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText("a\x01" "b\x7F" "c\xC2\x85" "d", out, truncated, err));
        CHECK_STREQ(out, "a b c d");
        CHECK_FALSE(truncated);
        CHECK_TRUE(err.empty());
    }
    {
        std::string out = "junk";
        bool truncated = true;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText("", out, truncated, err));
        CHECK_TRUE(out.empty());
        CHECK_FALSE(truncated);
        CHECK_TRUE(err.empty());

        out = "junk";
        truncated = true;
        CHECK_TRUE(SanitizeTranscriptText(" \t\r\n ", out, truncated, err));
        CHECK_TRUE(out.empty());
        CHECK_FALSE(truncated);
        CHECK_TRUE(err.empty());
    }
    {
        std::string out = "junk";
        bool truncated = true;
        std::string err;
        CHECK_FALSE(SanitizeTranscriptText("bad \xFF", out, truncated, err));
        CHECK_TRUE(out.empty());
        CHECK_FALSE(truncated);
        CHECK_FALSE(err.empty());

        out = "junk";
        truncated = true;
        err.clear();
        CHECK_TRUE(SanitizeTranscriptText(std::string("a\0b", 3), out, truncated, err));
        CHECK_STREQ(out, "a b");
        CHECK_FALSE(truncated);
        CHECK_TRUE(err.empty());
    }

    // SanitizeTranscriptText: truncation flag and boundary.
    {
        std::string out;
        bool truncated = false;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText(std::string(5000, 'z'), out, truncated, err));
        CHECK_EQ(out.size(), kMaxSttTranscriptBytes);
        CHECK_STREQ(out, std::string(kMaxSttTranscriptBytes, 'z'));
        CHECK_TRUE(truncated);
        CHECK_TRUE(ValidateUtf8(out));
    }
    {
        std::string exact(kMaxSttTranscriptBytes, 'e');
        std::string out = "junk";
        bool truncated = true;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText(exact, out, truncated, err));
        CHECK_STREQ(out, exact);
        CHECK_FALSE(truncated);

        std::string over(kMaxSttTranscriptBytes + 1, 'o');
        out = "junk";
        truncated = false;
        CHECK_TRUE(SanitizeTranscriptText(over, out, truncated, err));
        CHECK_EQ(out.size(), kMaxSttTranscriptBytes);
        CHECK_STREQ(out, std::string(kMaxSttTranscriptBytes, 'o'));
        CHECK_TRUE(truncated);
    }
    {
        // Multi-byte character straddling the 4096-byte boundary is dropped whole.
        std::string raw(kMaxSttTranscriptBytes - 1, 'a');
        raw += "\xE2\x82\xAC"; // 4095 + 3 = 4098 bytes
        std::string out;
        bool truncated = false;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText(raw, out, truncated, err));
        CHECK_EQ(out.size(), static_cast<std::size_t>(kMaxSttTranscriptBytes - 1));
        CHECK_STREQ(out, std::string(kMaxSttTranscriptBytes - 1, 'a'));
        CHECK_TRUE(truncated);
        CHECK_TRUE(ValidateUtf8(out));
    }
    {
        // Truncation leaving trailing spaces trims them.
        std::string raw(kMaxSttTranscriptBytes - 1, 'm');
        raw += " ";
        raw += std::string(100, 'n');
        std::string out;
        bool truncated = false;
        std::string err;
        CHECK_TRUE(SanitizeTranscriptText(raw, out, truncated, err));
        CHECK_EQ(out.size(), static_cast<std::size_t>(kMaxSttTranscriptBytes - 1));
        CHECK_STREQ(out, std::string(kMaxSttTranscriptBytes - 1, 'm'));
        CHECK_TRUE(truncated);
    }
}

// ---------------------------------------------------------------------------- path sandbox

std::string ExpectedFullPath(const std::string& rawRoot, const std::string& rel) {
    std::string root = rawRoot;
    for (std::size_t i = 0; i < root.size(); ++i) {
        if (root[i] == '\\') root[i] = '/';
    }
    while (root.size() > 1 && root[root.size() - 1] == '/') root.pop_back();
    std::string full = root + "/" + rel;
#ifdef _WIN32
    for (std::size_t i = 0; i < full.size(); ++i) {
        if (full[i] == '/') full[i] = '\\';
    }
#endif
    return full;
}

void ExpectResolve(const std::string& root,
                   const std::string& ref,
                   const std::string& wantRel) {
    std::string full = "junk";
    std::string rel = "junk";
    std::string err = "sentinel";
    CHECK_TRUE(ResolveAddonPath(root, ref, full, rel, err));
    CHECK_TRUE(err.empty());
    CHECK_STREQ(rel, wantRel);
    CHECK_STREQ(full, ExpectedFullPath(root, wantRel));
}

void ExpectResolveFail(const std::string& root, const std::string& ref, const char* label) {
    std::string full = "junk";
    std::string rel = "junk";
    std::string err = "sentinel";
    const bool ok = ResolveAddonPath(root, ref, full, rel, err);
    ++g_checks;
    if (ok) {
        Fail(__FILE__, __LINE__, std::string("expected rejection: ") + label +
            " (root=" + Show(root) + ", ref=" + Show(ref) + ")");
        return;
    }
    if (!full.empty() || !rel.empty() || err.empty()) {
        Fail(__FILE__, __LINE__, std::string("rejection did not clear outputs / set err: ") + label);
    }
}

void TestPathSandboxFull() {
    const std::string root = "/srv/wow/Interface/AddOns/TwowVoice";

    ExpectResolve(root, "voices/human/female_01.mp3", "voices/human/female_01.mp3");
    ExpectResolve(root + "///", "voices/a.mp3", "voices/a.mp3");
    ExpectResolve(root, "voices\\human\\male_02.wav", "voices/human/male_02.wav");
    ExpectResolve(root, "Interface/AddOns/TwowVoice/voices/b.wav", "voices/b.wav");
    ExpectResolve(root, "interface\\addons\\twowvoice\\voices\\c.mp3", "voices/c.mp3");
    ExpectResolve(root, "Interface/AddOns/TwowVoice/a.mp3", "a.mp3");
    ExpectResolve(root, "voices/" + std::string(80, 'a'), "voices/" + std::string(80, 'a'));
    ExpectResolve(root, std::string(80, 'b'), std::string(80, 'b'));
    ExpectResolve(root, "voices/AUX2.mp3", "voices/AUX2.mp3"); // not a reserved device name
    ExpectResolve(root, "voices/COM0.wav", "voices/COM0.wav"); // only COM1-COM9 are reserved
    ExpectResolve(root, "voices/..hidden.mp3", "voices/..hidden.mp3"); // not a traversal segment

    // Windows drive-style absolute root is accepted on both platforms.
    const std::string winRoot = "C:\\srv\\AddOns\\TwowVoice";
    ExpectResolve(winRoot, "voices\\a.mp3", "voices/a.mp3");

    // Prefix handling failures.
    ExpectResolveFail(root, "Interface/AddOns/OtherAddon/voices/a.mp3", "prefix other addon");
    ExpectResolveFail(root, "Interface/AddOns/TwowVoice2/voices/a.mp3", "prefix folder prefix match");
    ExpectResolveFail(root, "Interface/AddOns/TwowVoice", "prefix without inner path");
    ExpectResolveFail(root, "Interface/AddOns/TwowVoice/", "prefix trailing slash");
    ExpectResolveFail(root, "Interface/AddOns//voices/a.mp3", "prefix empty folder");

    // Empty, absolute, drive/ADS, traversal, structural rejections.
    ExpectResolveFail(root, "", "empty ref");
    ExpectResolveFail(root, ".", "dot");
    ExpectResolveFail(root, "..", "dotdot");
    ExpectResolveFail(root, "../secret.mp3", "leading traversal");
    ExpectResolveFail(root, "voices/../../secret.mp3", "nested traversal");
    ExpectResolveFail(root, "voices/../secret.mp3", "mid traversal");
    ExpectResolveFail(root, "voices/./a.mp3", "dot segment");
    ExpectResolveFail(root, "/etc/passwd", "posix absolute");
    ExpectResolveFail(root, "\\Windows\\System32\\evil.mp3", "backslash absolute");
    ExpectResolveFail(root, "C:/Windows/evil.mp3", "drive path");
    ExpectResolveFail(root, "voices/a.mp3:stream", "ADS colon");
    ExpectResolveFail(root, "voices//a.mp3", "empty segment");
    ExpectResolveFail(root, "voices/", "trailing slash");
    ExpectResolveFail(root, "voices/a.mp3/", "file trailing slash");
    ExpectResolveFail(root, "voices/ a.mp3", "leading space segment");
    ExpectResolveFail(root, "voices/a.mp3 ", "trailing space segment");
    ExpectResolveFail(root, "voices/a.", "trailing dot segment");
    ExpectResolveFail(root, "voices/CON", "reserved CON");
    ExpectResolveFail(root, "voices/con.mp3", "reserved CON.mp3");
    ExpectResolveFail(root, "voices/NUL.wav", "reserved NUL.wav");
    ExpectResolveFail(root, "voices/PRN", "reserved PRN");
    ExpectResolveFail(root, "voices/AUX", "reserved AUX");
    ExpectResolveFail(root, "voices/COM1.mp3", "reserved COM1");
    ExpectResolveFail(root, "voices/LPT9", "reserved LPT9");
    ExpectResolveFail(root, "voices/COM1 .mp3", "reserved COM1 with space");
    ExpectResolveFail(root, "voices/a\x01" "b.mp3", "control char in path");
    ExpectResolveFail(root, "voices/\xFF.mp3", "invalid UTF-8 in path");
    ExpectResolveFail(root, std::string("a\0b", 3), "NUL in path");
    ExpectResolveFail(root, std::string(81, 'c'), "segment over 80 bytes");
    ExpectResolveFail(root, std::string(261, 'd'), "raw path over 260 bytes");
    {
        // Four 61-byte segments: raw 247 <= 260, joined 247 > 240.
        const std::string seg(61, 's');
        const std::string raw = seg + "/" + seg + "/" + seg + "/" + seg;
        ExpectResolveFail(root, raw, "joined path over 240 bytes");
    }

    // Root validation failures.
    ExpectResolveFail("", "voices/a.mp3", "empty root");
    ExpectResolveFail("srv/wow/AddOns/TwowVoice", "voices/a.mp3", "relative root");
    ExpectResolveFail("voices", "voices/a.mp3", "bare relative root");
    ExpectResolveFail("/srv/wow/../AddOns/TwowVoice", "voices/a.mp3", "root with traversal");
    ExpectResolveFail("/", "voices/a.mp3", "root slash only");
    ExpectResolveFail("////", "voices/a.mp3", "root slashes only");
    ExpectResolveFail("/srv/\x01/AddOns/TwowVoice", "voices/a.mp3", "root control char");
    ExpectResolveFail("/srv/\xFF/AddOns/TwowVoice", "voices/a.mp3", "root invalid UTF-8");
    ExpectResolveFail("/" + std::string(520, 'r'), "voices/a.mp3", "root over 512 bytes");

    // Reference clip extension allowlist.
    CHECK_TRUE(HasAllowedReferenceExtension("voices/a.mp3"));
    CHECK_TRUE(HasAllowedReferenceExtension("voices/A.MP3"));
    CHECK_TRUE(HasAllowedReferenceExtension("voices/a.wav"));
    CHECK_TRUE(HasAllowedReferenceExtension("voices/A.WaV"));
    CHECK_TRUE(HasAllowedReferenceExtension("/full/path/clip.WAV"));
    CHECK_FALSE(HasAllowedReferenceExtension("voices/a.ogg"));
    CHECK_FALSE(HasAllowedReferenceExtension("voices/a.mp3.exe"));
    CHECK_FALSE(HasAllowedReferenceExtension("voices/a.opus"));
    CHECK_FALSE(HasAllowedReferenceExtension("voices/a"));
    CHECK_FALSE(HasAllowedReferenceExtension(""));
}

void TestTtsBackendPolicy() {
    // Backend parsing
    TtsBackend b = TtsBackend::Auto;
    CHECK_TRUE(ParseBackendArg("pocket", b) && b == TtsBackend::Pocket);
    CHECK_TRUE(ParseBackendArg("VITS", b) && b == TtsBackend::Vits);
    CHECK_TRUE(ParseBackendArg("piper", b) && b == TtsBackend::Vits);
    CHECK_TRUE(ParseBackendArg("auto", b) && b == TtsBackend::Auto);
    CHECK_FALSE(ParseBackendArg("sapi", b));

    // Layout auto-detection
    CHECK_TRUE(DetectBackendFromFiles(TtsBackend::Auto, true, false, false) == TtsBackend::Pocket);
    CHECK_TRUE(DetectBackendFromFiles(TtsBackend::Auto, false, true, true) == TtsBackend::Vits);
    CHECK_TRUE(DetectBackendFromFiles(TtsBackend::Auto, false, true, false) == TtsBackend::Auto);
    CHECK_TRUE(DetectBackendFromFiles(TtsBackend::Pocket, false, true, true) == TtsBackend::Auto);
    CHECK_TRUE(DetectBackendFromFiles(TtsBackend::Vits, true, false, false) == TtsBackend::Auto);

    // CLI option splitter (--name value & --name=value)
    std::string opt, val;
    bool inlineFlag = false;
    SplitCliOption("--threads=2", opt, inlineFlag, val);
    CHECK_TRUE(opt == "--threads" && inlineFlag && val == "2");
    SplitCliOption("--model", opt, inlineFlag, val);
    CHECK_TRUE(opt == "--model" && !inlineFlag && val.empty());
    SplitCliOption("--backend=vits", opt, inlineFlag, val);
    CHECK_TRUE(opt == "--backend" && inlineFlag && val == "vits");

    // VITS voiceKey parser + negative traversal/injection cases
    std::string modelId;
    int sid = -1;
    CHECK_TRUE(ParseVitsVoiceKey("vits:orc_male:0", modelId, sid) && modelId == "orc_male" && sid == 0);
    CHECK_TRUE(ParseVitsVoiceKey("vits:leaders:12", modelId, sid) && modelId == "leaders" && sid == 12);
    CHECK_FALSE(ParseVitsVoiceKey("vits:../evil:0", modelId, sid));
    CHECK_FALSE(ParseVitsVoiceKey("vits:orc_male:-1", modelId, sid));
    CHECK_FALSE(ParseVitsVoiceKey("vits:orc_male:99999", modelId, sid));
    CHECK_FALSE(ParseVitsVoiceKey("r2_human_m_a:v0", modelId, sid));

    // Versioned cache key separates backend, modelId, sid, speed, pitch
    const std::string k1 = MakeVersionedPcmCacheKey(TtsBackend::Pocket, "pocket", 0, "a.mp3", "en", 1.0f, 0.0f, "hi");
    const std::string k2 = MakeVersionedPcmCacheKey(TtsBackend::Vits, "orc_male", 0, "", "en", 1.0f, 0.0f, "hi");
    const std::string k3 = MakeVersionedPcmCacheKey(TtsBackend::Vits, "orc_male", 1, "", "en", 1.0f, 0.0f, "hi");
    const std::string k4 = MakeVersionedPcmCacheKey(TtsBackend::Vits, "orc_male", 1, "", "en", 1.0f, 2.0f, "hi");
    CHECK_TRUE(k1 != k2 && k2 != k3 && k3 != k4);

    // Relative TTL expiry check using real default SpeakPayload.expiryMs
    SpeakPayload defaultSpeak;
    CHECK_TRUE(defaultSpeak.expiryMs == kDefaultUtteranceExpiryMs);
    CHECK_FALSE(IsTtlExpired(defaultSpeak.expiryMs, 0u));
    CHECK_FALSE(IsTtlExpired(defaultSpeak.expiryMs, 5u));
    CHECK_FALSE(IsTtlExpired(defaultSpeak.expiryMs, defaultSpeak.expiryMs - 1u));
    CHECK_TRUE(IsTtlExpired(defaultSpeak.expiryMs, defaultSpeak.expiryMs));
    CHECK_TRUE(IsTtlExpired(defaultSpeak.expiryMs, defaultSpeak.expiryMs + 1u));
    CHECK_FALSE(IsTtlExpired(0u, 999999u));

    // ByteLruCache eviction & hit/miss accounting
    ByteLruCache<std::string, int> lru(100);
    int out = 0;
    CHECK_TRUE(lru.Put("a", 1, 60));
    CHECK_TRUE(lru.Put("b", 2, 40));
    CHECK_TRUE(lru.Get("a", out) && out == 1); // touches "a"; "b" is now LRU
    CHECK_TRUE(lru.Put("c", 3, 55));           // evicts "b" (leaves 60) then "a" (leaves 0), inserts "c" (55)
    CHECK_FALSE(lru.Get("b", out));
    CHECK_FALSE(lru.Get("a", out));
    CHECK_TRUE(lru.Get("c", out) && out == 3);
    CHECK_TRUE(lru.Evictions() == 2 && lru.Bytes() == 55);
    CHECK_TRUE(lru.Put("d", 4, 40));           // fits: 55 + 40 = 95 <= 100
    CHECK_TRUE(lru.Evictions() == 2 && lru.Bytes() == 95);
    CHECK_FALSE(lru.Put("huge", 9, 101));

    // Pitch shift clamping & resampling
    CHECK_TRUE(std::fabs(ComputePitchShiftRatio(0.0f) - 1.0f) < 1e-4f);
    CHECK_TRUE(std::fabs(ComputePitchShiftRatio(12.0f) - ComputePitchShiftRatio(6.0f)) < 1e-4f);
    CHECK_TRUE(std::fabs(ComputePitchShiftRatio(-12.0f) - ComputePitchShiftRatio(-6.0f)) < 1e-4f);
    std::vector<float> in(100, 0.5f), resampled;
    ApplyPitchResample(in, 2.0f, resampled);
    CHECK_TRUE(resampled.size() == 50u);

    // voice.json metadata parser (including has_espeak, empty, trailing junk, no partial mutation)
    VitsVoiceMetadata meta;
    const std::string vj = "{\"voice\":\"en-us\",\"has_espeak\":1,\"sample_rate\":22050,\"n_speakers\":7,"
                           "\"inference\":{\"noise_scale\":0.6,\"noise_w\":0.65,\"length_scale\":1.0}}";
    CHECK_TRUE(ParseVoiceJsonMetadata(vj, meta));
    CHECK_TRUE(meta.sampleRate == 22050 && meta.speakerCount == 7 && meta.hasEspeak && meta.espeakVoice == "en-us");
    CHECK_TRUE(std::fabs(meta.noiseScale - 0.6f) < 1e-4f);
    CHECK_FALSE(ParseVoiceJsonMetadata("", meta));
    CHECK_FALSE(ParseVoiceJsonMetadata("{}", meta));
    CHECK_FALSE(ParseVoiceJsonMetadata("{\"sample_rate\":100}", meta));
    CHECK_FALSE(ParseVoiceJsonMetadata("{\"sample_rate\":44100,\"n_speakers\":0}", meta));
    CHECK_TRUE(meta.sampleRate == 22050 && meta.speakerCount == 7); // unchanged on failed parse
    CHECK_FALSE(ParseVoiceJsonMetadata("{\"sample_rate\":22050abc}", meta));
}

void TestEspeakPhonemizerHelpers() {
    // Voice allowlist rejects injection / traversal / spaces
    CHECK_TRUE(IsSafeEspeakVoice("en-us"));
    CHECK_TRUE(IsSafeEspeakVoice("en-gb-scotland"));
    CHECK_TRUE(IsSafeEspeakVoice("es"));
    CHECK_FALSE(IsSafeEspeakVoice(""));
    CHECK_FALSE(IsSafeEspeakVoice("en;rm -rf /"));
    CHECK_FALSE(IsSafeEspeakVoice("../en"));

    // Strict UTF-8 decoding with IPA multi-byte codepoints (ˈ = U+02C8, ɑ = U+0251)
    std::vector<std::int32_t> cps;
    CHECK_TRUE(Utf8ToCodepoints("\xCB\x88h\xC9\x91", cps));
    CHECK_TRUE(cps.size() == 3u && cps[0] == 0x02C8 && cps[1] == 'h' && cps[2] == 0x0251);
    CHECK_FALSE(Utf8ToCodepoints("\xFF\xFE", cps));           // invalid bytes
    CHECK_FALSE(Utf8ToCodepoints("\xC0\xAF", cps));           // overlong '/'
    CHECK_FALSE(Utf8ToCodepoints("\xED\xA0\x80", cps));       // UTF-16 surrogate

    // Sentence splitting & flattened SherpaOnnxGenerationConfig buffers
    const std::vector<std::string> sents = SplitSentencesUtf8("Hello world. Ready!\nWait?");
    CHECK_TRUE(sents.size() == 3u && sents[0] == "Hello world." && sents[1] == "Ready!" && sents[2] == "Wait?");
    std::vector<std::int32_t> flat, lens;
    CHECK_TRUE(BuildEspeakPhonemeBuffer(sents, flat, lens));
    CHECK_TRUE(lens.size() == 3u && lens[0] == 12 && lens[1] == 6 && lens[2] == 5);
    CHECK_TRUE(static_cast<std::int32_t>(flat.size()) == lens[0] + lens[1] + lens[2]);
    std::vector<std::string> emptyList;
    CHECK_FALSE(BuildEspeakPhonemeBuffer(emptyList, flat, lens));

    // When compiled without TWOW_USE_ESPEAK_NG, phonemizer fails closed truthfully
    EspeakPhonemizer ph;
    std::string err;
    CHECK_FALSE(ph.Initialize("", "en-us", err));
    CHECK_FALSE(err.empty());
    CHECK_FALSE(ph.IsReady());
    CHECK_FALSE(ph.SetVoice("es", err));

    // VITS pack auto race/gender mapping + deterministic speaker id
    CHECK_TRUE(IsSafeVitsModelId("orc_male"));
    CHECK_TRUE(IsSafeVitsModelId("bloodelf_female"));
    CHECK_FALSE(IsSafeVitsModelId("../orc_male"));
    CHECK_FALSE(IsSafeVitsModelId(""));
    std::vector<std::string> avail;
    avail.push_back("bloodelf_female");
    avail.push_back("goblin_male");
    avail.push_back("human_female");
    avail.push_back("human_male");
    avail.push_back("orc_female");
    avail.push_back("orc_male");
    CHECK_TRUE(MapRaceSexToVitsModelId("2", 1u, avail) == "orc_male");
    CHECK_TRUE(MapRaceSexToVitsModelId("2", 2u, avail) == "orc_female");
    CHECK_TRUE(MapRaceSexToVitsModelId("10", 2u, avail) == "bloodelf_female");
    CHECK_TRUE(MapRaceSexToVitsModelId("highelf", 2u, avail) == "bloodelf_female");
    CHECK_TRUE(MapRaceSexToVitsModelId("9", 1u, avail) == "goblin_male");
    CHECK_TRUE(MapRaceSexToVitsModelId("scourge", 2u, avail) == "human_female");
    CHECK_TRUE(MapRaceSexToVitsModelId("", 0u, avail) == "human_male");
    const int sid1 = PickDeterministicVitsSpeakerId("Thrall", 7);
    const int sid2 = PickDeterministicVitsSpeakerId("thrall", 7);
    CHECK_TRUE(sid1 == sid2 && sid1 >= 0 && sid1 < 7);
    CHECK_TRUE(PickDeterministicVitsSpeakerId("Thrall", 1) == 0);
}

int RunAll() {
    TestByteCodecs();
    TestFrameCodec();
    TestLaunchHello();
    TestSpeakCodec();
    TestSttStartCodec();
    TestSttResultCodec();
    TestTextSanitizers();
    TestPathSandboxFull();
    TestTtsBackendPolicy();
    TestEspeakPhonemizerHelpers();
    return g_failures == 0 ? 0 : 1;
}

} // namespace

int main() {
    const int rc = RunAll();
    if (rc == 0) {
        std::cout << "PASS: " << g_checks << " checks in twow-voice-workers-tests\n";
    } else {
        std::cerr << "FAILED: " << g_failures << " of " << g_checks << " checks failed\n";
    }
    return rc;
}
