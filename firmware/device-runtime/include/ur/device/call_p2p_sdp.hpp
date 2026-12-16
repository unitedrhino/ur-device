/* 文件说明：P2P answerer 只接受与 libpeer 固定 answer 布局完全匹配的有界远端
 * offer。 */
#ifndef UR_DEVICE_CALL_P2P_SDP_HPP
#define UR_DEVICE_CALL_P2P_SDP_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace ur::device {
namespace call_sdp {

enum class MediaMode { Voice, Video };

constexpr std::size_t kMaxOfferBytes =
    8095; // libpeer SDP 固定缓冲含末尾NUL共8096字节。
constexpr std::size_t kMaxLineBytes =
    255; // peer_connection_set_remote_description 的行缓冲为256字节。
constexpr std::size_t kMaxCandidates =
    10; // libpeer Agent 固定只容纳10个远端候选。

/* ValidateCandidateLine 限制 libpeer ice_candidate_from_description
 * 的无宽度%s目标字段。 */
inline bool ValidateCandidateLine(std::string_view line) {
  constexpr std::string_view prefix = "a=candidate:";
  if (line.substr(0, prefix.size()) != prefix)
    return false;
  line.remove_prefix(prefix.size());
  std::string_view fields[8];
  std::size_t count = 0;
  while (!line.empty() && count < 8) {
    const auto separator = line.find(' ');
    fields[count++] = line.substr(0, separator);
    if (separator == std::string_view::npos) {
      line = {};
      break;
    }
    line.remove_prefix(separator + 1);
    if (line.empty() || line.front() == ' ')
      return false;
  }
  if (count < 8 || fields[0].empty() || fields[0].size() > 32 ||
      fields[1] != "1" || fields[2].size() > 32 || fields[3].size() > 10 ||
      fields[5].size() > 5 || (fields[2] != "udp" && fields[2] != "UDP") ||
      fields[4].empty() || fields[4].size() >= 46 || fields[6] != "typ" ||
      (fields[7] != "host" && fields[7] != "srflx" && fields[7] != "relay"))
    return false;
  for (char ch : fields[0])
    if (ch <= 0x20 || ch == 0x7f)
      return false;
  std::uint64_t priority = 0;
  for (char ch : fields[3]) {
    if (ch < '0' || ch > '9')
      return false;
    priority = priority * 10 + static_cast<unsigned>(ch - '0');
    if (priority > 0xffffffffULL)
      return false;
  }
  unsigned port = 0;
  for (char ch : fields[5]) {
    if (ch < '0' || ch > '9')
      return false;
    port = port * 10 + static_cast<unsigned>(ch - '0');
    if (port > 65535)
      return false;
  }
  if (port == 0 || priority == 0)
    return false;
  for (char ch : fields[4])
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
          (ch >= 'A' && ch <= 'F') || ch == '.' || ch == ':'))
      return false;
  return true;
}

/* ValidateP2PRemoteDescription 只接受固定布局video H264/96 + audio
 * Opus/111双向描述。 libpeer
 * offer可用passive或actpass；answer固定active，避免双方同时作为DTLS服务端。 */
inline bool ValidateP2PRemoteDescription(std::string_view sdp, bool is_offer,
                                         MediaMode mode) {
  const bool video_mode = mode == MediaMode::Video;
  if (sdp.empty() || sdp.size() > kMaxOfferBytes ||
      sdp.find('\0') != std::string_view::npos || sdp.size() < 2 ||
      sdp.substr(sdp.size() - 2) != "\r\n")
    return false;

  enum class Section { Session, Video, Audio };
  Section section = Section::Session;
  unsigned media_count = 0, video_mid = 0, audio_mid = 0;
  unsigned video_direction = 0, audio_direction = 0;
  unsigned video_codec = 0, audio_codec = 0, video_fmtp = 0, audio_fmtp = 0;
  std::uint32_t video_ssrc = 0, audio_ssrc = 0;
  unsigned candidate_count = 0;
  unsigned bundle_count = 0;
  bool version = false, origin = false, name = false, timing = false;
  bool ice_ufrag = false, ice_pwd = false, fingerprint = false, setup = false;

  for (std::size_t offset = 0; offset < sdp.size();) {
    const std::size_t end = sdp.find("\r\n", offset);
    if (end == std::string_view::npos)
      return false;
    const auto line = sdp.substr(offset, end - offset);
    if (line.empty() || line.size() > kMaxLineBytes ||
        line.find('\n') != std::string_view::npos ||
        line.find('\r') != std::string_view::npos)
      return false;
    offset = end + 2;

    if (line == "v=0") {
      if (section != Section::Session || version)
        return false;
      version = true;
    } else if (line.substr(0, 2) == "o=") {
      if (section != Section::Session || origin)
        return false;
      origin = true;
    } else if (line.substr(0, 2) == "s=") {
      if (section != Section::Session || name)
        return false;
      name = true;
    } else if (line.substr(0, 2) == "t=") {
      if (section != Section::Session || timing)
        return false;
      timing = true;
    } else if (line.substr(0, 2) == "m=") {
      ++media_count;
      if (video_mode && media_count == 1 &&
          line == "m=video 9 UDP/TLS/RTP/SAVPF 96")
        section = Section::Video;
      else if (media_count == (video_mode ? 2U : 1U) &&
               line == "m=audio 9 UDP/TLS/RTP/SAVPF 111")
        section = Section::Audio;
      else
        return false;
    } else if (line ==
               (video_mode ? "a=group:BUNDLE 1 2" : "a=group:BUNDLE 2")) {
      if (section != Section::Session || ++bundle_count != 1)
        return false;
    } else if (line == "a=sendrecv") {
      if (section == Section::Video)
        ++video_direction;
      else if (section == Section::Audio)
        ++audio_direction;
      else
        return false;
    } else if (line == "a=sendonly" || line == "a=recvonly" ||
               line == "a=inactive") {
      return false;
    } else if (line == "a=mid:1") {
      if (section != Section::Video || ++video_mid != 1)
        return false;
    } else if (line == "a=mid:2") {
      if (section != Section::Audio || ++audio_mid != 1)
        return false;
    } else if (line == "a=rtpmap:96 H264/90000") {
      if (section != Section::Video || ++video_codec != 1)
        return false;
    } else if (line == "a=rtpmap:111 opus/48000/2") {
      if (section != Section::Audio || ++audio_codec != 1)
        return false;
    } else if (line.substr(0, 9) == "a=rtpmap:") {
      return false;
    } else if (line == "a=fmtp:96 "
                       "profile-level-id=42e01f;level-asymmetry-allowed=1" ||
               line == "a=fmtp:96 "
                       "profile-level-id=42e01f;level-asymmetry-allowed=1;"
                       "packetization-mode=1" ||
               line == "a=fmtp:96 "
                       "profile-level-id=42e01f;packetization-mode=1;level-"
                       "asymmetry-allowed=1") {
      if (section != Section::Video || ++video_fmtp != 1)
        return false;
    } else if (line == "a=fmtp:111 minptime=10;useinbandfec=1" ||
               line == "a=fmtp:111 useinbandfec=1;minptime=10") {
      if (section != Section::Audio || ++audio_fmtp != 1)
        return false;
    } else if (line.substr(0, 7) == "a=fmtp:") {
      // 未列入固定 H264/Opus profile 的参数不交给固定answer生成器处理。
      return false;
    } else if (line.substr(0, 12) == "a=ice-ufrag:") {
      if (section != Section::Session || ice_ufrag || line.size() <= 12)
        return false;
      ice_ufrag = true;
    } else if (line.substr(0, 10) == "a=ice-pwd:") {
      if (section != Section::Session || ice_pwd || line.size() <= 10)
        return false;
      ice_pwd = true;
    } else if (line.substr(0, 22) == "a=fingerprint:sha-256 ") {
      if (section != Section::Session || fingerprint || line.size() <= 22)
        return false;
      fingerprint = true;
    } else if (line == "a=setup:actpass" || line == "a=setup:active" ||
               line == "a=setup:passive") {
      if (section != Section::Session || setup ||
          (is_offer ? (line != "a=setup:actpass" && line != "a=setup:passive")
                    : line != "a=setup:active"))
        return false;
      setup = true;
    } else if (line.substr(0, 7) == "a=ssrc:") {
      const auto separator = line.find(' ', 7);
      if (separator == std::string_view::npos || separator == 7)
        return false;
      std::uint64_t parsed_ssrc = 0;
      for (std::size_t i = 7; i < separator; ++i) {
        const char ch = line[i];
        if (ch < '0' || ch > '9')
          return false;
        parsed_ssrc = parsed_ssrc * 10 + static_cast<unsigned>(ch - '0');
        if (parsed_ssrc > 0xffffffffULL)
          return false;
      }
      if (parsed_ssrc == 0 || (line.substr(separator + 1, 6) != "cname:" &&
                               line.substr(separator + 1, 5) != "msid:"))
        return false;
      auto &media_ssrc = section == Section::Video ? video_ssrc : audio_ssrc;
      if ((section != Section::Video && section != Section::Audio) ||
          (media_ssrc != 0 && media_ssrc != parsed_ssrc))
        return false;
      media_ssrc = static_cast<std::uint32_t>(parsed_ssrc);
    } else if (line.substr(0, 12) == "a=candidate:") {
      if (++candidate_count > kMaxCandidates || !ValidateCandidateLine(line))
        return false;
    } else if (line.substr(0, 10) == "a=rtcp-fb:") {
      const auto separator = line.find(' ');
      if (separator == std::string_view::npos)
        return false;
      const auto payload = line.substr(0, separator);
      const auto feedback = line.substr(separator + 1);
      const bool correct_payload =
          (section == Section::Video && payload == "a=rtcp-fb:96") ||
          (section == Section::Audio && payload == "a=rtcp-fb:111");
      if (!correct_payload ||
          (feedback != "nack" && feedback != "nack pli" &&
           feedback != "goog-remb" && feedback != "transport-cc"))
        return false;
    } else if (line == "a=rtcp-mux" || line == "a=rtcp-rsize" ||
               line.substr(0, 2) == "c=" || line.substr(0, 9) == "a=extmap:" ||
               line.substr(0, 7) == "a=ssrc:" ||
               line.substr(0, 7) == "a=msid:" ||
               line.substr(0, 16) == "a=msid-semantic:" ||
               line == "a=extmap-allow-mixed" ||
               line == "a=ice-options:trickle" ||
               line == "a=end-of-candidates") {
      // 这些属性不改变本地 answer 的媒体数量、顺序、方向或编解码选择。
    } else {
      // 未识别字段默认拒绝，避免将未审查的协商属性传给不完整的 SDP 解析器。
      return false;
    }
  }

  return version && origin && name && timing && bundle_count == 1 &&
         media_count == (video_mode ? 2U : 1U) &&
         video_mid == (video_mode ? 1U : 0U) && audio_mid == 1 &&
         video_direction == (video_mode ? 1U : 0U) && audio_direction == 1 &&
         video_codec == (video_mode ? 1U : 0U) && audio_codec == 1 &&
         video_fmtp == (video_mode ? 1U : 0U) && audio_fmtp <= 1U &&
         (video_mode ? (video_ssrc != 0 && video_ssrc != audio_ssrc)
                     : video_ssrc == 0) &&
         audio_ssrc != 0 && ice_ufrag && ice_pwd && fingerprint && setup &&
         candidate_count > 0;
}

/* ValidateP2PRemoteOffer 与 ValidateP2PRemoteAnswer
 * 按SDP角色分别封装严格形状校验。 */
inline bool ValidateP2PRemoteOffer(std::string_view sdp,
                                   MediaMode mode = MediaMode::Video) {
  return ValidateP2PRemoteDescription(sdp, true, mode);
}
inline bool ValidateP2PRemoteAnswer(std::string_view sdp,
                                    MediaMode mode = MediaMode::Video) {
  return ValidateP2PRemoteDescription(sdp, false, mode);
}

/* CopyValidatedP2PRemoteOffer
 * 校验后复制完整SDP并写入NUL；容量不足或输入非法时不写输出。 */
inline bool CopyValidatedP2PRemoteOffer(std::string_view sdp, char *output,
                                        std::size_t capacity,
                                        MediaMode mode = MediaMode::Video) {
  if (output == nullptr || !ValidateP2PRemoteOffer(sdp, mode) ||
      capacity <= sdp.size())
    return false;
  std::memcpy(output, sdp.data(), sdp.size());
  output[sdp.size()] = '\0';
  return true;
}

/* ValidateP2PIceServerUrl 只接受 agent_gather_candidate 可识别的STUN/TURN
 * IPv4/域名:端口URL；UDP TURN 不含查询参数，TLS TURN 不由此设备栈使用。 */
inline bool ValidateP2PIceServerUrl(std::string_view url) {
  constexpr std::string_view stun_prefix = "stun:";
  constexpr std::string_view turn_prefix = "turn:";
  const bool is_stun = url.size() > stun_prefix.size() && url.substr(0, stun_prefix.size()) == stun_prefix;
  const bool is_turn = url.size() > turn_prefix.size() && url.substr(0, turn_prefix.size()) == turn_prefix;
  if ((!is_stun && !is_turn) ||
      url.find_first_of("/?#@[]") != std::string_view::npos)
    return false;
  const std::string_view prefix = is_turn ? turn_prefix : stun_prefix;
  const auto colon = url.find(':', prefix.size());
  if (colon == std::string_view::npos || colon == prefix.size() ||
      colon + 1 == url.size())
    return false;
  const auto host = url.substr(prefix.size(), colon - prefix.size());
  const auto port_text = url.substr(colon + 1);
  if (host.size() > 63 || port_text.size() > 5)
    return false;
  bool numeric_ipv4 = true;
  std::size_t label_start = 0;
  for (std::size_t i = 0; i < host.size(); ++i) {
    const char ch = host[i];
    if (!(ch >= '0' && ch <= '9') && ch != '.')
      numeric_ipv4 = false;
    if (!(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z') &&
        !(ch >= '0' && ch <= '9') && ch != '.' && ch != '-')
      return false;
    if (ch == '.') {
      if (i == label_start || host[i - 1] == '-')
        return false;
      label_start = i + 1;
    } else if (i == label_start && ch == '-') {
      return false;
    }
  }
  if (label_start == host.size() || host.back() == '-')
    return false;
  unsigned port = 0;
  for (char ch : port_text) {
    if (ch < '0' || ch > '9')
      return false;
    port = port * 10 + static_cast<unsigned>(ch - '0');
  }
  if (port == 0 || port > 65535)
    return false;
  if (numeric_ipv4) {
    unsigned octets = 0;
    std::size_t start = 0;
    while (start < host.size()) {
      const auto dot = host.find('.', start);
      const auto end = dot == std::string_view::npos ? host.size() : dot;
      if (end == start || end - start > 3)
        return false;
      unsigned value = 0;
      for (std::size_t i = start; i < end; ++i)
        value = value * 10 + static_cast<unsigned>(host[i] - '0');
      if (value > 255)
        return false;
      ++octets;
      if (dot == std::string_view::npos)
        break;
      start = dot + 1;
    }
    if (octets != 4)
      return false;
  }
  return true;
}

} // namespace call_sdp
} // namespace ur::device

#endif // UR_DEVICE_CALL_P2P_SDP_HPP
