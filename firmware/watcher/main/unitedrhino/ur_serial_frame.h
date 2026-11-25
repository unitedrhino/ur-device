// 串口换网帧：纯字节流解析，不依赖驱动、RTOS 或日志，可在主机上验证。
// 帧格式为 URWF 魔数、类型、载荷长度、载荷和 CRC32；CRC 覆盖类型、长度与载荷，
// 与主机脚本的标准 CRC-32（小端）一致。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace watcher {

constexpr size_t kSerialFrameMagicSize = 4;  // 帧头魔数字节数。
constexpr size_t kSerialFrameHeaderSize = 6;  // 魔数、类型与载荷长度。
constexpr size_t kSerialFrameCrcSize = 4;  // 帧尾 CRC32 字节数。
constexpr size_t kSerialSsidMax = 32;  // Wi-Fi 名称上限，不含终止符。
constexpr size_t kSerialPasswordMax = 64;  // Wi-Fi 密码上限，不含终止符。
// kSerialPayloadMax 是 Candidate 的最大载荷：名称长度 1 字节，随后是名称与密码。
constexpr size_t kSerialPayloadMax = 1 + kSerialSsidMax + kSerialPasswordMax;
constexpr size_t kSerialFrameMax = kSerialFrameHeaderSize + kSerialPayloadMax + kSerialFrameCrcSize;
constexpr uint32_t kSerialIdleTimeoutMs = 1000;  // 半截帧超过该时长无后续字节即丢弃。

// SerialFrameType 的数字属于主机脚本合同；新增类型只能追加。
enum class SerialFrameType : uint8_t { Begin = 1, Candidate = 2 };

// SerialFrame 是单帧的有界副本；Candidate 载荷含密码，用后必须 Clear。
struct SerialFrame {
    SerialFrameType type = SerialFrameType::Begin;  // 帧类型。
    uint8_t length = 0;  // 有效载荷字节数。
    uint8_t payload[kSerialPayloadMax]{};  // Candidate 为名称长度、名称与密码的原始字节。

    // Clear 抹除载荷，结束凭据副本的生命周期；经 volatile 写入，避免被优化掉。
    void Clear() {
        volatile uint8_t* sink = payload;
        for (size_t i = 0; i < sizeof(payload); ++i) sink[i] = 0;
        type = SerialFrameType::Begin;
        length = 0;
    }
};

// SerialCandidate 是校验后的凭据副本；调用方用完必须 Clear。
struct SerialCandidate {
    char ssid[kSerialSsidMax + 1]{};  // 以 NUL 结尾的 Wi-Fi 名称。
    char password[kSerialPasswordMax + 1]{};  // 以 NUL 结尾的密码，开放网络为空串。

    // Clear 抹除名称与密码。
    void Clear() {
        volatile char* ssid_sink = ssid;
        volatile char* password_sink = password;
        for (size_t i = 0; i < sizeof(ssid); ++i) ssid_sink[i] = 0;
        for (size_t i = 0; i < sizeof(password); ++i) password_sink[i] = 0;
    }
};

// SerialFrameParser 从噪声、分片与背靠背帧的字节流中恢复完整帧；同一实例只由一个任务驱动。
class SerialFrameParser {
public:
    SerialFrameParser() = default;
    SerialFrameParser(const SerialFrameParser&) = delete;
    SerialFrameParser& operator=(const SerialFrameParser&) = delete;

    // Reset 丢弃半截帧并抹除残留字节，用于超时或退出换网。
    void Reset() { Erase(); }

    // Feed 处理一批字节：得到完整且校验通过的帧时写入 frame 并返回本批中已处理的前缀字节数
    // （噪声计入前缀，先前调用已缓冲的字节不重复计入），调用方应从返回位置继续；
    // 返回 0 表示本批未成帧，已全部吸收。
    size_t Feed(const uint8_t* data, size_t size, SerialFrame& frame) {
        if (data == nullptr) return 0;
        size_t handled = 0;
        while (handled < size) {
            // 合法帧最长等于缓冲；写满仍不成帧说明头部是巧合命中的噪声，先让出位置。
            if (used_ == sizeof(buffer_)) DropOldest();
            buffer_[used_++] = data[handled++];
            // 头部不再是合法帧前缀时丢弃最旧字节，使噪声之后的真正帧头重新对齐。
            while (used_ != 0 && !PrefixValid()) DropOldest();
            if (used_ >= kSerialFrameHeaderSize && used_ >= ExpectedSize()) {
                if (Decode(frame)) {
                    Erase();
                    return handled;
                }
                // 长度已满足却校验失败：这个帧头属于噪声，移位后继续寻找。
                DropOldest();
            }
        }
        return 0;
    }

    // Busy 表示已缓冲半截帧，调用方据此计时并最终 Reset。
    bool Busy() const { return used_ != 0; }

private:
    static constexpr uint8_t kMagic[kSerialFrameMagicSize] = {'U', 'R', 'W', 'F'};

    // PrefixValid 判断缓冲是否仍是某个合法帧的前缀，用于尽早丢弃噪声。
    bool PrefixValid() const {
        const size_t magic = used_ < kSerialFrameMagicSize ? used_ : kSerialFrameMagicSize;
        for (size_t i = 0; i < magic; ++i)
            if (buffer_[i] != kMagic[i]) return false;
        if (used_ <= kSerialFrameMagicSize) return true;
        const auto type = static_cast<SerialFrameType>(buffer_[kSerialFrameMagicSize]);
        if (type != SerialFrameType::Begin && type != SerialFrameType::Candidate) return false;
        if (used_ <= kSerialFrameMagicSize + 1) return true;
        return buffer_[kSerialFrameHeaderSize - 1] <= kSerialPayloadMax;
    }

    // ExpectedSize 是当前帧头声明的整帧长度。
    size_t ExpectedSize() const {
        return kSerialFrameHeaderSize + buffer_[kSerialFrameHeaderSize - 1] + kSerialFrameCrcSize;
    }

    // DropOldest 丢弃最旧字节，其余前移；不清零，残留字节由 Erase 统一抹除。
    void DropOldest() {
        for (size_t i = 1; i < used_; ++i) buffer_[i - 1] = buffer_[i];
        --used_;
    }

    // Erase 清空并抹除缓冲，半截帧里可能已有密码字节。
    void Erase() {
        volatile uint8_t* sink = buffer_;
        for (size_t i = 0; i < sizeof(buffer_); ++i) sink[i] = 0;
        used_ = 0;
    }

    // Decode 校验 CRC 并复制载荷，失败时不修改 frame。
    bool Decode(SerialFrame& frame) const {
        const size_t crc_at = kSerialFrameHeaderSize + buffer_[kSerialFrameHeaderSize - 1];
        uint32_t expected = 0;
        for (size_t i = 0; i < kSerialFrameCrcSize; ++i)
            expected |= static_cast<uint32_t>(buffer_[crc_at + i]) << (8 * i);
        if (Crc32(buffer_ + kSerialFrameMagicSize, crc_at - kSerialFrameMagicSize) != expected)
            return false;
        frame.Clear();
        frame.type = static_cast<SerialFrameType>(buffer_[kSerialFrameMagicSize]);
        frame.length = buffer_[kSerialFrameHeaderSize - 1];
        std::memcpy(frame.payload, buffer_ + kSerialFrameHeaderSize, frame.length);
        return true;
    }

    // Crc32 是标准 CRC-32（反射多项式），逐位计算以避免常驻查表。
    static uint32_t Crc32(const uint8_t* data, size_t size) {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < size; ++i) {
            crc ^= data[i];
            for (unsigned bit = 0; bit < 8; ++bit)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        return crc ^ 0xFFFFFFFFu;
    }

    uint8_t buffer_[kSerialFrameMax]{};  // 当前正在拼接的帧，从下标 0 起存放。
    size_t used_ = 0;  // 已缓冲的字节数。
};

// DecodeCandidate 校验 Candidate 载荷边界并生成 NUL 结尾副本。名称与密码内不允许 NUL 字节，
// 否则按 C 字符串保存时会被截断成另一组凭据；失败时不修改 candidate。
inline bool DecodeCandidate(const SerialFrame& frame, SerialCandidate& candidate) {
    if (frame.type != SerialFrameType::Candidate || frame.length == 0) return false;
    const size_t ssid_length = frame.payload[0];
    if (ssid_length == 0 || ssid_length > kSerialSsidMax) return false;
    const size_t password_length = frame.length - 1 - ssid_length;
    if (password_length > kSerialPasswordMax) return false;
    const uint8_t* ssid = frame.payload + 1;
    const uint8_t* password = ssid + ssid_length;
    if (std::memchr(ssid, 0, ssid_length) != nullptr) return false;
    if (password_length != 0 && std::memchr(password, 0, password_length) != nullptr) return false;
    candidate.Clear();
    std::memcpy(candidate.ssid, ssid, ssid_length);
    if (password_length != 0) std::memcpy(candidate.password, password, password_length);
    return true;
}

}  // namespace watcher
