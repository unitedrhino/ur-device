// 串口换网帧解析：分片、噪声重同步、校验失败丢弃与凭据边界；不代替真实串口与驱动验收。
#include "ur_serial_frame.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using watcher::SerialCandidate;
using watcher::SerialFrame;
using watcher::SerialFrameParser;
using watcher::SerialFrameType;

// Crc32 独立复算标准 CRC-32，使测试不依赖解析器内部实现。
uint32_t Crc32(const std::vector<uint8_t>& data, size_t begin, size_t end) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = begin; i < end; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

// Build 按 URWF、类型、长度、载荷、CRC 组帧；传入 crc 用于构造校验失败的帧。
std::vector<uint8_t> Build(uint8_t type, const std::vector<uint8_t>& payload, int crc = -1) {
    std::vector<uint8_t> frame{'U', 'R', 'W', 'F', type, static_cast<uint8_t>(payload.size())};
    frame.insert(frame.end(), payload.begin(), payload.end());
    const uint32_t value = crc >= 0 ? static_cast<uint32_t>(crc) : Crc32(frame, 4, frame.size());
    for (unsigned i = 0; i < 4; ++i) frame.push_back(static_cast<uint8_t>(value >> (8 * i)));
    return frame;
}

// Candidate 生成候选载荷：名称长度、名称、密码。
std::vector<uint8_t> Candidate(const std::string& ssid, const std::string& password) {
    std::vector<uint8_t> payload{static_cast<uint8_t>(ssid.size())};
    payload.insert(payload.end(), ssid.begin(), ssid.end());
    payload.insert(payload.end(), password.begin(), password.end());
    return payload;
}

// WholeFrameIsDecodedInOneCall 整帧一次到达时返回的已处理长度等于帧长，载荷原样复制。
void WholeFrameIsDecodedInOneCall() {
    const auto stream = Build(1, {});
    SerialFrameParser parser;
    SerialFrame frame;
    assert(parser.Feed(stream.data(), stream.size(), frame) == stream.size());
    assert(frame.type == SerialFrameType::Begin && frame.length == 0 && !parser.Busy());
    assert(parser.Feed(stream.data(), stream.size(), frame) == stream.size());
}

// SplitFramesRecoverAcrossArbitraryCuts 每一种切分位置都能还原同一帧，含全 0xFF 与含魔数的凭据。
void SplitFramesRecoverAcrossArbitraryCuts() {
    const std::string ssid(32, static_cast<char>(0xFF));
    std::string secret(64, 'x');
    secret.replace(0, 3, "URW");
    secret.replace(10, 4, "URWF");
    secret[30] = static_cast<char>(0xFF);
    secret[60] = '\x01';
    const auto stream = Build(2, Candidate(ssid, secret));
    for (size_t cut = 1; cut < stream.size(); ++cut) {
        SerialFrameParser parser;
        SerialFrame frame;
        size_t handled = parser.Feed(stream.data(), cut, frame);
        assert(handled == 0 && parser.Busy());
        // 返回值只计本次输入中的前缀，先前调用已缓冲的字节不重复计入。
        handled = parser.Feed(stream.data() + cut, stream.size() - cut, frame);
        assert(handled == stream.size() - cut);
        SerialCandidate candidate;
        assert(watcher::DecodeCandidate(frame, candidate));
        assert(std::strcmp(candidate.ssid, ssid.c_str()) == 0);
        assert(std::strcmp(candidate.password, secret.c_str()) == 0);
    }
}

// BackToBackFramesAreDeliveredInOrder 同批两个帧按顺序各自返回，第二个从第一个之后的位置继续。
void BackToBackFramesAreDeliveredInOrder() {
    auto stream = Build(1, {});
    const auto second = Build(2, Candidate("home", "secret"));
    stream.insert(stream.end(), second.begin(), second.end());
    SerialFrameParser parser;
    SerialFrame frame;
    assert(parser.Feed(stream.data(), stream.size(), frame) == 10);
    assert(frame.type == SerialFrameType::Begin);
    assert(parser.Feed(stream.data() + 10, stream.size() - 10, frame) == second.size());
    SerialCandidate candidate;
    assert(watcher::DecodeCandidate(frame, candidate));
    assert(std::strcmp(candidate.ssid, "home") == 0 && std::strcmp(candidate.password, "secret") == 0);
}

// NoiseBeforeFrameIsSkipped 前导噪声含残缺或重复的魔数时仍能对齐到真正的帧头。
void NoiseBeforeFrameIsSkipped() {
    const std::vector<uint8_t> noise{0x00, 'U', 0xFF, 'U', 'R', 0x7F, 'U', 'R', 'W', 0x00, 'X',
                                     'U', 'R', 'W', 'F', 3, 0x00, 0x00, 0x00, 0x00, 0x00};
    auto stream = noise;
    const auto frame = Build(2, Candidate("net", "pw"));
    stream.insert(stream.end(), frame.begin(), frame.end());
    SerialFrameParser parser;
    SerialFrame out;
    assert(parser.Feed(stream.data(), stream.size(), out) == noise.size() + frame.size());
    assert(out.type == SerialFrameType::Candidate && out.length == 6);
}

// CorruptedFrameIsDroppedAndNextOneRecovers CRC 不符的帧被丢弃，不影响紧随其后的有效帧。
void CorruptedFrameIsDroppedAndNextOneRecovers() {
    auto stream = Build(2, Candidate("net", "wrong"), 0x12345678);
    const auto valid = Build(1, {});
    stream.insert(stream.end(), valid.begin(), valid.end());
    SerialFrameParser parser;
    SerialFrame out;
    assert(parser.Feed(stream.data(), stream.size(), out) == stream.size());
    assert(out.type == SerialFrameType::Begin);
}

// InvalidHeadersAreRejectedImmediately 超长载荷与未知类型不会等待数据，也不产生帧。
void InvalidHeadersAreRejectedImmediately() {
    for (const auto& head : {std::vector<uint8_t>{'U', 'R', 'W', 'F', 2, 98},
                             std::vector<uint8_t>{'U', 'R', 'W', 'F', 3, 4},
                             std::vector<uint8_t>{'U', 'R', 'W', 'F', 0, 0}}) {
        SerialFrameParser parser;
        SerialFrame out;
        std::vector<uint8_t> stream = head;
        stream.resize(head.size() + 120, 0x41);
        assert(parser.Feed(stream.data(), stream.size(), out) == 0);
        assert(!parser.Busy());
    }
}

// ResetDiscardsHalfFrame 半截候选被 Reset 后，其余字节不会拼成帧，也不保留旧密码。
void ResetDiscardsHalfFrame() {
    const auto stream = Build(2, Candidate("net", "secret-payload"));
    SerialFrameParser parser;
    SerialFrame out;
    assert(parser.Feed(stream.data(), 7, out) == 0 && parser.Busy());
    parser.Reset();
    assert(!parser.Busy());
    assert(parser.Feed(stream.data() + 7, stream.size() - 7, out) == 0);
    const auto fresh = Build(2, Candidate("next", "pw"));
    assert(parser.Feed(fresh.data(), fresh.size(), out) == fresh.size());
    SerialCandidate candidate;
    assert(watcher::DecodeCandidate(out, candidate));
    assert(std::strcmp(candidate.ssid, "next") == 0 && std::strcmp(candidate.password, "pw") == 0);
}

// CandidateBoundariesAreEnforced 名称 1-32 字节、密码 0-64 字节；越界、NUL 与非候选帧一律拒绝。
void CandidateBoundariesAreEnforced() {
    SerialFrameParser parser;
    SerialFrame frame;
    SerialCandidate candidate;
    const std::string full_name(32, 'n');
    const std::string full_password(64, 'p');
    const auto largest = Build(2, Candidate(full_name, full_password));
    assert(largest.size() == watcher::kSerialFrameMax);
    assert(parser.Feed(largest.data(), largest.size(), frame) == largest.size());
    assert(watcher::DecodeCandidate(frame, candidate));
    assert(std::strcmp(candidate.ssid, full_name.c_str()) == 0);
    assert(std::strcmp(candidate.password, full_password.c_str()) == 0);

    const auto open = Build(2, Candidate(full_name, ""));
    assert(parser.Feed(open.data(), open.size(), frame) == open.size());
    assert(watcher::DecodeCandidate(frame, candidate) && candidate.password[0] == '\0');

    // 名称 33 字节加最短密码共 35 字节，未超载荷上限，必须由候选解码拒绝。
    const auto long_name = Build(2, Candidate(std::string(33, 'n'), "p"));
    assert(parser.Feed(long_name.data(), long_name.size(), frame) == long_name.size());
    assert(!watcher::DecodeCandidate(frame, candidate));
    const auto empty_name = Build(2, Candidate("", "pw"));
    assert(parser.Feed(empty_name.data(), empty_name.size(), frame) == empty_name.size());
    assert(!watcher::DecodeCandidate(frame, candidate));

    auto embedded = Candidate("net", "ab");
    embedded.push_back(0);
    embedded.push_back('c');
    const auto nul_password = Build(2, embedded);
    assert(parser.Feed(nul_password.data(), nul_password.size(), frame) == nul_password.size());
    assert(!watcher::DecodeCandidate(frame, candidate));
    embedded = Candidate("ne", "pw");
    embedded[3] = 0;
    const auto nul_name = Build(2, embedded);
    assert(parser.Feed(nul_name.data(), nul_name.size(), frame) == nul_name.size());
    assert(!watcher::DecodeCandidate(frame, candidate));

    const auto begin = Build(1, Candidate("net", "pw"));
    assert(parser.Feed(begin.data(), begin.size(), frame) == begin.size());
    assert(!watcher::DecodeCandidate(frame, candidate));
    assert(frame.length == 6);
    frame.Clear();
    assert(frame.type == SerialFrameType::Begin && frame.length == 0);
    for (uint8_t byte : frame.payload) assert(byte == 0);
}

}  // namespace

// Interop 从标准输入读取主机脚本生成的字节流，按帧输出十六进制凭据，供 Python 对拍。
int Interop() {
    SerialFrameParser parser;
    SerialFrame frame;
    uint8_t chunk[64];
    size_t count = 0;
    while ((count = std::fread(chunk, 1, sizeof(chunk), stdin)) != 0) {
        const uint8_t* next = chunk;
        while (count != 0) {
            const size_t handled = parser.Feed(next, count, frame);
            if (handled == 0) break;
            next += handled;
            count -= handled;
            if (frame.type == SerialFrameType::Begin) {
                std::puts("B");
            } else {
                SerialCandidate candidate;
                assert(watcher::DecodeCandidate(frame, candidate));
                std::printf("C ");
                for (const char* p = candidate.ssid; *p != '\0'; ++p)
                    std::printf("%02x", static_cast<unsigned char>(*p));
                std::printf(" ");
                for (const char* p = candidate.password; *p != '\0'; ++p)
                    std::printf("%02x", static_cast<unsigned char>(*p));
                std::puts("");
                candidate.Clear();
            }
            frame.Clear();
        }
    }
    std::puts("END");
    return 0;
}

// main 默认运行全部解析用例；传入 --interop 时进入主机脚本对拍模式。
int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--interop") == 0) return Interop();
    WholeFrameIsDecodedInOneCall();
    SplitFramesRecoverAcrossArbitraryCuts();
    BackToBackFramesAreDeliveredInOrder();
    NoiseBeforeFrameIsSkipped();
    CorruptedFrameIsDroppedAndNextOneRecovers();
    InvalidHeadersAreRejectedImmediately();
    ResetDiscardsHalfFrame();
    CandidateBoundariesAreEnforced();
    return 0;
}
