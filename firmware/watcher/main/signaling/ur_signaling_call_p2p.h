/* 文件说明：humanCall PeerMedia 专用的P2P ICE配置、角色协商与传输状态映射。 */
#ifndef UR_SIGNALING_CALL_P2P_H
#define UR_SIGNALING_CALL_P2P_H

#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

#include "peer_connection.h"
#include "ur/device/call_p2p_sdp.hpp"

namespace ur::device::call_p2p {

enum class Role { Offerer, Answerer };

/* IceConfiguration 持有本次授权STUN URL，保证PeerConfiguration借用指针的整个Peer生命周期有效。
 * 空URL表示host-only；TURN、STUNS、IPv6及libpeer不支持的URL拒绝配置。 */
class IceConfiguration {
public:
    bool Configure(std::string_view url) {
        if (!url.empty() && !call_sdp::ValidateP2PIceServerUrl(url)) {
            Clear();
            return false;
        }
        if (url.empty())
            url_.clear();
        else
            url_.assign(url.data(), url.size());
        configured_ = true;
        return true;
    }

    bool configured() const { return configured_; }
    const char* stun_url() const { return url_.empty() ? nullptr : url_.c_str(); }
    void Clear() {
        url_.clear();
        configured_ = false;
    }

private:
    std::string url_;          // PeerConfiguration 借用的STUN URL，直到销毁Peer后才清空。
    bool configured_ = false;  // 区分尚未配置与显式host-only空配置。
};

/* PeerApi 只包装角色协商需要的libpeer入口，便于主机可执行测试使用同一调度逻辑。 */
struct PeerApi {
    void (*set_remote_description)(PeerConnection*, const char*, SdpType);
    const char* (*create_offer)(PeerConnection*);
    const char* (*create_answer)(PeerConnection*);
    PeerConnectionState (*get_state)(PeerConnection*);
};

/* BeginDescription 只在上层明确授权接听/协商开始后执行；answerer先安装已验证且NUL终止的offer。
 * remote_buffer由调用者提供有界缓冲；创建本地描述成功后由调用者立即复制输出。 */
inline bool BeginDescription(PeerConnection* pc, call_sdp::MediaMode media_mode, Role role,
                             bool start_authorized, std::string_view remote_offer,
                             char* remote_buffer, std::size_t remote_capacity, const PeerApi& api,
                             const char** local_sdp) {
    if (local_sdp == nullptr)
        return false;
    *local_sdp = nullptr;
    if (pc == nullptr || !start_authorized || api.set_remote_description == nullptr ||
        api.create_offer == nullptr || api.create_answer == nullptr)
        return false;
    if (role == Role::Answerer) {
        if (remote_offer.data() == remote_buffer) {
            if (!call_sdp::ValidateP2PRemoteOffer(remote_offer, media_mode) ||
                remote_buffer == nullptr || remote_capacity <= remote_offer.size() ||
                remote_buffer[remote_offer.size()] != '\0')
                return false;
        } else if (!call_sdp::CopyValidatedP2PRemoteOffer(remote_offer, remote_buffer,
                                                          remote_capacity, media_mode)) {
            return false;
        }
        api.set_remote_description(pc, remote_buffer, SDP_TYPE_OFFER);
        *local_sdp = api.create_answer(pc);
    } else {
        if (!remote_offer.empty())
            return false;
        *local_sdp = api.create_offer(pc);
    }
    return *local_sdp != nullptr;
}

/* LocalDescriptionLength 有界查找libpeer返回的C SDP终止符，防止未终止/超长数据进入发布缓冲。 */
inline bool LocalDescriptionLength(const char* sdp, std::size_t* length) {
    if (sdp == nullptr || length == nullptr)
        return false;
    const auto* end =
        static_cast<const char*>(std::memchr(sdp, '\0', call_sdp::kMaxOfferBytes + 1));
    if (end == nullptr || end == sdp)
        return false;
    *length = static_cast<std::size_t>(end - sdp);
    return true;
}

/* P2PLocalDescriptionSize 计算P2P本地SDP安全输出长度，并核对视频轨的FU-A参数可协商。 */
inline bool P2PLocalDescriptionSize(const char* sdp, call_sdp::MediaMode media_mode,
                                    std::size_t* output_size) {
    const bool has_video = media_mode == call_sdp::MediaMode::Video;
    std::size_t input_size = 0;
    if (output_size == nullptr || !LocalDescriptionLength(sdp, &input_size) ||
        input_size > call_sdp::kMaxOfferBytes)
        return false;
    const std::string_view description(sdp, input_size);
    if (description.size() < 2 || description.substr(description.size() - 2) != "\r\n")
        return false;
    for (std::size_t offset = 0; offset < description.size();) {
        const auto end = description.find("\r\n", offset);
        if (end == std::string_view::npos || end - offset > call_sdp::kMaxLineBytes)
            return false;
        offset = end + 2;
    }
    constexpr std::string_view kVideoLine = "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n";
    constexpr std::string_view kAudioLine = "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n";
    constexpr std::string_view kFmtpLine =
        "a=fmtp:96 profile-level-id=42e01f;level-asymmetry-allowed=1\r\n";
    const auto video = description.find(kVideoLine);
    const auto audio = description.find(kAudioLine);
    const bool video_present = video != std::string_view::npos;
    const auto media_marker = description.find("m=");
    if (video_present != has_video || audio == std::string_view::npos ||
        (has_video ? (video >= audio || description.find("m=", video + 2) != audio ||
                      description.find("m=", audio + 2) != std::string_view::npos)
                   : (media_marker != audio ||
                      description.find("m=", audio + 2) != std::string_view::npos)))
        return false;
    if (has_video) {
        const auto fmtp = description.find(kFmtpLine);
        if (fmtp == std::string_view::npos ||
            description.find(kFmtpLine, fmtp + kFmtpLine.size()) != std::string_view::npos)
            return false;
        *output_size = input_size + sizeof(";packetization-mode=1") - 1;
    } else {
        *output_size = input_size;
    }
    return *output_size <= call_sdp::kMaxOfferBytes;
}

/* CopyP2PLocalDescription 安全复制本地SDP；H264发送使用FU-A，故明确输出packetization-mode=1。 */
inline bool CopyP2PLocalDescription(const char* sdp, call_sdp::MediaMode media_mode, char* output,
                                    std::size_t capacity, std::size_t* output_size) {
    const bool has_video = media_mode == call_sdp::MediaMode::Video;
    std::size_t input_size = 0, required = 0;
    if (output == nullptr || output_size == nullptr || !LocalDescriptionLength(sdp, &input_size) ||
        !P2PLocalDescriptionSize(sdp, media_mode, &required) || capacity <= required)
        return false;
    const std::string_view description(sdp, input_size);
    if (has_video) {
        constexpr std::string_view kFmtpLine =
            "a=fmtp:96 profile-level-id=42e01f;level-asymmetry-allowed=1";
        const auto fmtp = description.find(kFmtpLine);
        const auto before_crlf = fmtp + kFmtpLine.size();
        std::memcpy(output, description.data(), before_crlf);
        constexpr char kMode[] = ";packetization-mode=1";
        std::memcpy(output + before_crlf, kMode, sizeof(kMode) - 1);
        std::memcpy(output + before_crlf + sizeof(kMode) - 1, description.data() + before_crlf,
                    input_size - before_crlf);
        output[required] = '\0';
    } else {
        std::memcpy(output, description.data(), input_size);
        output[input_size] = '\0';
    }
    *output_size = required;
    return true;
}

/* TransportState 返回libpeer真实对外Peer状态；CONNECTED仅在ICE选中后DTLS-SRTP完成时出现。 */
inline PeerConnectionState TransportState(PeerConnection* pc, const PeerApi& api) {
    return pc == nullptr || api.get_state == nullptr ? PEER_CONNECTION_CLOSED : api.get_state(pc);
}

}  // namespace ur::device::call_p2p

#endif  // UR_SIGNALING_CALL_P2P_H
