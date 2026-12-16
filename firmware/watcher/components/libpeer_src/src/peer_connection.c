#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "agent.h"
#include "config.h"
#include "dtls_srtp.h"
#include "peer.h"
#include "peer_connection.h"

#include "ports.h"
#include "rtcp.h"
#include "rtp.h"
#include "sctp.h"
#include "sdp.h"

#ifdef ESP_PLATFORM
#include <esp_log.h>
#include <esp_timer.h>
#endif

/* 连接阶段打点：ESP-IDF 下输出毫秒级时间戳，主机测试构建为空操作。 */
#ifdef ESP_PLATFORM
#define PEER_CONN_TRACE(stage)                                                 \
  ESP_LOGI("peer_conn", "[connect-ms] stage=" stage " t=%lld",                 \
           (long long)(esp_timer_get_time() / 1000))
#else
#define PEER_CONN_TRACE(stage) ((void)0)
#endif

#define STATE_CHANGED(pc, curr_state)                                 \
  if (pc->oniceconnectionstatechange && pc->state != curr_state) {    \
    pc->oniceconnectionstatechange(curr_state, pc->config.user_data); \
    pc->state = curr_state;                                           \
  }

struct PeerConnection {
  PeerConfiguration config;
  PeerConnectionState state;
  Agent agent;
  DtlsSrtp dtls_srtp;
  Sctp sctp;
  DtlsSrtpRole role;
  char remote_fingerprint[DTLS_SRTP_FINGERPRINT_LENGTH];

  char sdp[CONFIG_SDP_BUFFER_SIZE];

  void (*onicecandidate)(char* sdp, void* user_data);
  void (*oniceconnectionstatechange)(PeerConnectionState state, void* user_data);
  void (*on_connected)(void* userdata);
  void (*on_receiver_packet_loss)(float fraction_loss, uint32_t total_loss, void* user_data);

  uint8_t temp_buf[CONFIG_MTU];
  uint8_t agent_buf[CONFIG_MTU];
  int agent_ret;

  RtpEncoder artp_encoder;
  RtpEncoder vrtp_encoder;
  RtpDecoder vrtp_decoder;
  RtpDecoder artp_decoder;

  uint32_t remote_assrc;
  uint32_t remote_vssrc;

  /* ice_selected 打点去重：selected_pair 由空变非空后仅记录一次。 */
  int ice_selected_traced;

  /* DTLS 启动门控：selected_pair 首次出现的时间（ms，0 表示尚未进入门控）、
   * 是否已放行，以及等待期间从 socket 取走但尚未交给 mbedtls 的 DTLS 首包
   * 长度（包体暂存在 temp_buf，握手开始后由 udp_recv 一次性取走）。 */
  uint32_t dtls_gate_started_at;
  int dtls_gate_released;
  int dtls_gate_packet_len;
};

static void peer_connection_outgoing_rtp_packet(uint8_t* data, size_t size, void* user_data) {
  PeerConnection* pc = (PeerConnection*)user_data;
  int packet_len = (int)size;

  if (dtls_srtp_encrypt_rtp_packet(&pc->dtls_srtp, data, &packet_len) != 0) {
    return;
  }

  agent_send(&pc->agent, data, packet_len);
}

static int peer_connection_dtls_srtp_recv(void* ctx, unsigned char* buf, size_t len) {
  int recv_max = 0;
  int ret = -1;
  DtlsSrtp* dtls_srtp = (DtlsSrtp*)ctx;
  PeerConnection* pc = (PeerConnection*)dtls_srtp->user_data;

  /* 门控等待期间收到的 DTLS 首包已由 agent_recv 从 socket 取走，这里一次性
   * 交给 mbedtls；否则该包丢失会让握手等一次重传。 */
  if (pc->dtls_gate_packet_len > 0) {
    int gate_len = pc->dtls_gate_packet_len;
    if (gate_len > (int)len) {
      gate_len = (int)len;
    }
    memcpy(buf, pc->temp_buf, gate_len);
    pc->dtls_gate_packet_len = 0;
    ESP_LOGI("peer_conn", "[connect-ms] stage=dtls_rx len=%d t=%llu", gate_len,
             (unsigned long long)(esp_timer_get_time() / 1000));
    return gate_len;
  }

  if (pc->agent_ret > 0 && pc->agent_ret <= len) {
    memcpy(buf, pc->agent_buf, pc->agent_ret);
    return pc->agent_ret;
  }

  while (recv_max < CONFIG_TLS_READ_TIMEOUT && pc->state == PEER_CONNECTION_CHECKING) {
    ret = agent_recv(&pc->agent, buf, len);

    if (ret > 0) {
      ESP_LOGI("peer_conn", "[connect-ms] stage=dtls_rx len=%d t=%llu", ret,
               (unsigned long long)(esp_timer_get_time() / 1000));
      break;
    }

    recv_max++;
  }
  return ret;
}

static int peer_connection_dtls_srtp_send(void* ctx, const uint8_t* buf, size_t len) {
  DtlsSrtp* dtls_srtp = (DtlsSrtp*)ctx;
  PeerConnection* pc = (PeerConnection*)dtls_srtp->user_data;

  ESP_LOGI("peer_conn", "[connect-ms] stage=dtls_tx len=%d t=%llu", (int)len,
           (unsigned long long)(esp_timer_get_time() / 1000));
  return agent_send(&pc->agent, buf, len);
}

static void peer_connection_incoming_rtcp(PeerConnection* pc, uint8_t* buf, size_t len) {
  RtcpHeader* rtcp_header;
  size_t pos = 0;

  while (pos < len) {
    rtcp_header = (RtcpHeader*)(buf + pos);

    switch (rtcp_header->type) {
      case RTCP_RR:
        LOGD("RTCP_PR");
        if (rtcp_header_rc(rtcp_header) > 0) {
// TODO: REMB, GCC ...etc
#if 0
          RtcpRr rtcp_rr = rtcp_parse_rr(buf);
          uint32_t fraction = ntohl(rtcp_rr.report_block[0].flcnpl) >> 24;
          uint32_t total = ntohl(rtcp_rr.report_block[0].flcnpl) & 0x00FFFFFF;
          if(pc->on_receiver_packet_loss && fraction > 0) {

            pc->on_receiver_packet_loss((float)fraction/256.0, total, pc->config.user_data);
          }
#endif
        }
        break;
      case RTCP_PSFB: {
        int fmt = rtcp_header_rc(rtcp_header);
        LOGD("RTCP_PSFB %d", fmt);
        // PLI and FIR
        if ((fmt == 1 || fmt == 4) && pc->config.on_request_keyframe) {
          pc->config.on_request_keyframe(pc->config.user_data);
        }
      }
      default:
        break;
    }

    pos += 4 * ntohs(rtcp_header->length) + 4;
  }
}

const char* peer_connection_state_to_string(PeerConnectionState state) {
  switch (state) {
    case PEER_CONNECTION_NEW:
      return "new";
    case PEER_CONNECTION_CHECKING:
      return "checking";
    case PEER_CONNECTION_CONNECTED:
      return "connected";
    case PEER_CONNECTION_FAILED:
      return "failed";
    case PEER_CONNECTION_CLOSED:
      return "closed";
    case PEER_CONNECTION_DISCONNECTED:
      return "disconnected";
    default:
      return "unknown";
  }
}

PeerConnectionState peer_connection_get_state(PeerConnection* pc) {
  return pc->state;
}

void* peer_connection_get_sctp(PeerConnection* pc) {
  return &pc->sctp;
}

PeerConnection* peer_connection_create(PeerConfiguration* config) {
  PeerConnection* pc = calloc(1, sizeof(PeerConnection));
  if (!pc) {
    return NULL;
  }

  memcpy(&pc->config, config, sizeof(PeerConfiguration));

  if (agent_create(&pc->agent) < 0) {
    /* socket 创建失败时 agent 不可用（fd 为 -1 会触发 FD_SET(-1) 未定义行为），
     * 直接失败返回；调用方 OpenPeer 已按 nullptr 处理。 */
    LOGE("Failed to create agent sockets.");
    free(pc);
    return NULL;
  }

  memset(&pc->sctp, 0, sizeof(pc->sctp));

  if (pc->config.audio_codec) {
    rtp_encoder_init(&pc->artp_encoder, pc->config.audio_codec,
                     peer_connection_outgoing_rtp_packet, (void*)pc);

    rtp_decoder_init(&pc->artp_decoder, pc->config.audio_codec,
                     pc->config.onaudiotrack, pc->config.user_data);
  }

  if (pc->config.video_codec) {
    rtp_encoder_init(&pc->vrtp_encoder, pc->config.video_codec,
                     peer_connection_outgoing_rtp_packet, (void*)pc);

    rtp_decoder_init(&pc->vrtp_decoder, pc->config.video_codec,
                     pc->config.onvideotrack, pc->config.user_data);
  }

  return pc;
}

void peer_connection_destroy(PeerConnection* pc) {
  if (pc) {
    sctp_destroy_association(&pc->sctp);
    dtls_srtp_deinit(&pc->dtls_srtp);
    agent_destroy(&pc->agent);
    free(pc);
    pc = NULL;
  }
}

void peer_connection_close(PeerConnection* pc) {
  pc->state = PEER_CONNECTION_CLOSED;
}

int peer_connection_send_audio(PeerConnection* pc, const uint8_t* buf, size_t len) {
  if (pc->state != PEER_CONNECTION_CONNECTED) {
    // LOGE("dtls_srtp not connected");
    return -1;
  }
  return rtp_encoder_encode(&pc->artp_encoder, buf, len);
}

int peer_connection_send_video(PeerConnection* pc, const uint8_t* buf, size_t len) {
  if (pc->state != PEER_CONNECTION_CONNECTED) {
    // LOGE("dtls_srtp not connected");
    return -1;
  }
  return rtp_encoder_encode(&pc->vrtp_encoder, buf, len);
}

int peer_connection_datachannel_send(PeerConnection* pc, char* message, size_t len) {
  return peer_connection_datachannel_send_sid(pc, message, len, 0);
}

int peer_connection_datachannel_send_sid(PeerConnection* pc, char* message, size_t len, uint16_t sid) {
  if (!sctp_is_connected(&pc->sctp)) {
    LOGE("sctp not connected");
    return -1;
  }
  if (pc->config.datachannel == DATA_CHANNEL_STRING)
    return sctp_outgoing_data(&pc->sctp, message, len, PPID_STRING, sid);
  else
    return sctp_outgoing_data(&pc->sctp, message, len, PPID_BINARY, sid);
}

int peer_connection_create_datachannel(PeerConnection* pc, DecpChannelType channel_type, uint16_t priority, uint32_t reliability_parameter, char* label, char* protocol) {
  return peer_connection_create_datachannel_sid(pc, channel_type, priority, reliability_parameter, label, protocol, 0);
}

int peer_connection_create_datachannel_sid(PeerConnection* pc, DecpChannelType channel_type, uint16_t priority, uint32_t reliability_parameter, char* label, char* protocol, uint16_t sid) {
  int rtrn = -1;

  if (!sctp_is_connected(&pc->sctp)) {
    LOGE("sctp not connected");
    return rtrn;
  }

  //  0                   1                   2                   3
  //  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  // |  Message Type |  Channel Type |            Priority           |
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  // |                    Reliability Parameter                      |
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  // |         Label Length          |       Protocol Length         |
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  // |                                                               |
  // |                             Label                             |
  // |                                                               |
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  // |                                                               |
  // |                            Protocol                           |
  // |                                                               |
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  int msg_size = 12 + strlen(label) + strlen(protocol);
  uint16_t priority_big_endian = htons(priority);
  uint32_t reliability_big_endian = htonl(reliability_parameter);
  uint16_t label_length = htons(strlen(label));
  uint16_t protocol_length = htons(strlen(protocol));
  char* msg = calloc(1, msg_size);
  if (!msg) {
    return rtrn;
  }

  msg[0] = DATA_CHANNEL_OPEN;
  msg[1] = (uint8_t)channel_type;
  memcpy(msg + 2, &priority_big_endian, sizeof(uint16_t));
  memcpy(msg + 4, &reliability_big_endian, sizeof(uint32_t));
  memcpy(msg + 8, &label_length, sizeof(uint16_t));
  memcpy(msg + 10, &protocol_length, sizeof(uint16_t));
  memcpy(msg + 12, label, strlen(label));
  memcpy(msg + 12 + strlen(label), protocol, strlen(protocol));

  rtrn = sctp_outgoing_data(&pc->sctp, msg, msg_size, PPID_CONTROL, sid);
  free(msg);
  return rtrn;
}

static char* peer_connection_dtls_role_setup_value(DtlsSrtpRole d) {
  return d == DTLS_SRTP_ROLE_SERVER ? "a=setup:passive" : "a=setup:active";
}

#ifdef ESP_PLATFORM
/* peer_connection_ice_type_name 将内部分配的候选类型映射为 SDP 同名文本，
 * 供真机验收日志明确区分 host 直连与 srflx/relay 选路，不输出 ICE 凭据。 */
static const char* peer_connection_ice_type_name(IceCandidateType type) {
  switch (type) {
    case ICE_CANDIDATE_TYPE_HOST:
      return "host";
    case ICE_CANDIDATE_TYPE_SRFLX:
      return "srflx";
    case ICE_CANDIDATE_TYPE_PRFLX:
      return "prflx";
    case ICE_CANDIDATE_TYPE_RELAY:
      return "relay";
    default:
      return "unknown";
  }
}

/* peer_connection_trace_selected_pair 输出最终选中候选对的地址、端口与类型；
 * 仅在 selected_pair 首次出现时调用，避免诊断日志写入影响媒体路径。 */
static void peer_connection_trace_selected_pair(const PeerConnection* pc) {
  const IceCandidatePair* pair = pc->agent.selected_pair;
  if (pair == NULL || pair->local == NULL || pair->remote == NULL) {
    return;
  }
  char local_addr[ADDRSTRLEN] = {0};
  char remote_addr[ADDRSTRLEN] = {0};
  addr_to_string(&pair->local->addr, local_addr, sizeof(local_addr));
  addr_to_string(&pair->remote->addr, remote_addr, sizeof(remote_addr));
  ESP_LOGI("peer_conn",
           "[connect-ms] stage=ice_pair local=%s:%u local_type=%s remote=%s:%u remote_type=%s "
           "t=%llu",
           local_addr, pair->local->addr.port,
           peer_connection_ice_type_name(pair->local->type), remote_addr,
           pair->remote->addr.port, peer_connection_ice_type_name(pair->remote->type),
           (unsigned long long)(esp_timer_get_time() / 1000));
}
#endif

int peer_connection_loop(PeerConnection* pc) {
  uint32_t ssrc = 0;
  memset(pc->agent_buf, 0, sizeof(pc->agent_buf));
  pc->agent_ret = -1;
  switch (pc->state) {
    case PEER_CONNECTION_NEW:
      break;

    case PEER_CONNECTION_CHECKING:
      if (pc->agent.selected_pair) {
        /* selected_pair 由空变非空只打一次，避免 10ms 轮询重复输出。 */
        if (!pc->ice_selected_traced) {
          pc->ice_selected_traced = 1;
          pc->dtls_gate_started_at = ports_get_epoch_time();
          PEER_CONN_TRACE("ice_selected");
#ifdef ESP_PLATFORM
          peer_connection_trace_selected_pair(pc);
#endif
          PEER_CONN_TRACE("dtls_gate_wait");
        }
        /* DTLS 启动门控：ICE 选中只说明候选对可用，平台侧 DTLS 往往尚未
         * 就绪，立即握手会让首包被丢、等一次重传（实测 dtls_begin→end
         * 约 850ms）。平台收到我方 USE-CANDIDATE 后会发起触发检查（对端
         * binding request），收到该请求后再等 30ms 让平台处理我方的
         * binding 响应并启动 DTLS；平台不发触发检查时最多等 200ms 兜底。
         * 等待期间继续收包，若直接收到 DTLS 数据则暂存并立即放行。 */
        if (!pc->dtls_gate_released) {
          uint32_t now = ports_get_epoch_time();
          int release = -1;

          if (pc->agent.remote_binding_seen) {
            if (now - pc->agent.remote_binding_at >= 30) {
              release = 1;
            }
          } else if (now - pc->dtls_gate_started_at >= 200) {
            release = 0;
          }

          if (pc->dtls_gate_packet_len > 0) {
            release = 1;
          } else if (release < 0) {
            int ret = agent_recv(&pc->agent, pc->temp_buf, sizeof(pc->temp_buf));
            if (ret > 0) {
              /* agent_recv 在 STUN 报文上返回 0；返回 >0 说明对端 DTLS
               * 数据已到，对端必然就绪，暂存后立即放行。 */
              pc->dtls_gate_packet_len = ret;
              release = 1;
            }
          }

          if (release < 0) {
            break;
          }

          pc->dtls_gate_released = 1;
          ESP_LOGI("peer_conn", "[connect-ms] stage=dtls_gate_ready release=%d t=%llu",
                   release, (unsigned long long)(esp_timer_get_time() / 1000));
        }
        // if ice candidate pass the connectivity check, then we can start DTLS-SRTP handshake
        PEER_CONN_TRACE("dtls_begin");
        dtls_srtp_handshake(&pc->dtls_srtp, NULL,
                            pc->remote_fingerprint);
        PEER_CONN_TRACE("dtls_end");
      } else {
        int early = agent_connectivity_check(&pc->agent, pc->temp_buf, sizeof(pc->temp_buf));
        if (early > 0) {
          /* 对端先完成ICE并发送DTLS时暂存首包，等待本端候选对成功后交给mbedTLS。 */
          pc->dtls_gate_packet_len = early;
        }
      }

      if (pc->dtls_srtp.state == DTLS_SRTP_STATE_CONNECTED) {
        LOGD("DTLS-SRTP handshake done");
        if (pc->config.datachannel) {
          LOGI("Creating SCTP association");
          sctp_create_association(&pc->sctp, &pc->dtls_srtp);
          pc->sctp.userdata = pc->config.user_data;
        }

        STATE_CHANGED(pc, PEER_CONNECTION_CONNECTED);
      }
      break;
    case PEER_CONNECTION_CONNECTED:
      if ((pc->agent_ret = agent_recv(&pc->agent, pc->agent_buf, sizeof(pc->agent_buf))) > 0) {
        LOGD("agent_recv %d", pc->agent_ret);

        if (rtcp_probe(pc->agent_buf, pc->agent_ret)) {
          LOGD("Got RTCP packet");
          dtls_srtp_decrypt_rtcp_packet(&pc->dtls_srtp, pc->agent_buf, &pc->agent_ret);
          peer_connection_incoming_rtcp(pc, pc->agent_buf, pc->agent_ret);

        } else if (dtls_srtp_probe(pc->agent_buf)) {
          int ret = dtls_srtp_read(&pc->dtls_srtp, pc->temp_buf, sizeof(pc->temp_buf));
          LOGD("Got DTLS data %d", ret);

          if (ret > 0) {
            sctp_incoming_data(&pc->sctp, (char*)pc->temp_buf, ret);
          }

        } else if (rtp_packet_validate(pc->agent_buf, pc->agent_ret)) {
          LOGD("Got RTP packet");

          dtls_srtp_decrypt_rtp_packet(&pc->dtls_srtp, pc->agent_buf, &pc->agent_ret);

          ssrc = rtp_get_ssrc(pc->agent_buf);
          if (ssrc == pc->remote_assrc) {
            rtp_decoder_decode(&pc->artp_decoder, pc->agent_buf, pc->agent_ret);
          } else if (ssrc == pc->remote_vssrc) {
            rtp_decoder_decode(&pc->vrtp_decoder, pc->agent_buf, pc->agent_ret);
          }

        } else {
          LOGW("Unknown data");
        }
      }

#if CONFIG_STUN_KEEPALIVE_INTERVAL > 0
      {
        const uint32_t now = ports_get_epoch_time();
        const uint32_t elapsed =
            (uint32_t)(now - pc->agent.binding_request_sent_time);

        if (pc->agent.binding_request_pending) {
          const uint32_t pending_elapsed =
              (uint32_t)(now - pc->agent.binding_request_started_time);
          if (pending_elapsed >= CONFIG_STUN_KEEPALIVE_TIMEOUT) {
            LOGW("STUN keepalive response timeout");
            STATE_CHANGED(pc, PEER_CONNECTION_CLOSED);
          } else if (elapsed >= CONFIG_STUN_KEEPALIVE_INTERVAL) {
            /* 单次STUN保活丢包时按周期重发新事务，超时只从首次待响应起算。 */
            if (agent_send_binding_request(&pc->agent) < 0) {
              LOGW("Failed to resend STUN keepalive");
            } else {
              LOGD("Resent STUN keepalive");
            }
          }
        } else if (elapsed >= CONFIG_STUN_KEEPALIVE_INTERVAL) {
          if (agent_send_binding_request(&pc->agent) < 0) {
            LOGW("Failed to send STUN keepalive");
          } else {
            LOGD("Sent STUN keepalive");
          }
        }
      }
#endif

      break;
    case PEER_CONNECTION_FAILED:
      break;
    case PEER_CONNECTION_DISCONNECTED:
      break;
    case PEER_CONNECTION_CLOSED:
      break;
    default:
      break;
  }

  return 0;
}

void peer_connection_set_remote_description(PeerConnection* pc, const char* sdp, SdpType type) {
  char* start = (char*)sdp;
  char* line = NULL;
  char buf[256];
  char* val_start = NULL;
  uint32_t* ssrc = NULL;
  DtlsSrtpRole role = DTLS_SRTP_ROLE_SERVER;
  int is_update = 0;
  Agent* agent = &pc->agent;

  while ((line = strstr(start, "\r\n"))) {
    line = strstr(start, "\r\n");
    strncpy(buf, start, line - start);
    buf[line - start] = '\0';

    if (strstr(buf, "a=setup:passive")) {
      role = DTLS_SRTP_ROLE_CLIENT;
    }

    if (strstr(buf, "a=fingerprint")) {
      const char* fingerprint = buf + 22;
      size_t fingerprint_len = strlen(fingerprint);

      if (fingerprint_len >= sizeof(pc->remote_fingerprint)) {
        LOGE("remote fingerprint is too long");
        return;
      }
      memcpy(pc->remote_fingerprint, fingerprint, fingerprint_len + 1);
    }

    if (strstr(buf, "a=ice-ufrag") &&
        strlen(agent->remote_ufrag) != 0 &&
        (strncmp(buf + strlen("a=ice-ufrag:"), agent->remote_ufrag, strlen(agent->remote_ufrag)) == 0)) {
      is_update = 1;
    }

    if (strstr(buf, "m=video")) {
      ssrc = &pc->remote_vssrc;
    } else if (strstr(buf, "m=audio")) {
      ssrc = &pc->remote_assrc;
    }

    if ((val_start = strstr(buf, "a=ssrc:")) && ssrc) {
      *ssrc = strtoul(val_start + 7, NULL, 10);
      LOGD("SSRC: %" PRIu32, *ssrc);
      ssrc = NULL;
    }

    start = line + 2;
  }

  if (is_update) {
    return;
  }

  agent_set_remote_description(&pc->agent, (char*)sdp);
  agent_update_candidate_pairs(&pc->agent);
  if (pc->state == PEER_CONNECTION_NEW) {
    STATE_CHANGED(pc, PEER_CONNECTION_CHECKING);
  }
}

void peer_connection_set_local_description(PeerConnection* pc, const char* sdp, SdpType sdp_type) {
  // just for gathering ICE candidates
  if (pc->state == PEER_CONNECTION_CONNECTED) {
    return;
  }
  pc->sctp.connected = 0;

  dtls_srtp_deinit(&pc->dtls_srtp);
  memset(&pc->dtls_srtp, 0, sizeof(pc->dtls_srtp));

  switch (sdp_type) {
    case SDP_TYPE_OFFER:
      pc->role = DTLS_SRTP_ROLE_SERVER;
      agent_clear_candidates(&pc->agent);
      pc->agent.mode = AGENT_MODE_CONTROLLING;
      break;
    case SDP_TYPE_ANSWER:
      pc->role = DTLS_SRTP_ROLE_CLIENT;
      pc->agent.mode = AGENT_MODE_CONTROLLED;
      break;
    default:
      break;
  }

  /* libsrtp 全局初始化随首个 Peer 创建执行一次（上游 peer_init 无人调用，
   * srtp_create 未初始化必失败——真机 inbound SRTP session 创建失败根因）。 */
  peer_init();
  if (dtls_srtp_init(&pc->dtls_srtp, pc->role, pc) != 0) {
    LOGE("dtls_srtp_init failed");
    STATE_CHANGED(pc, PEER_CONNECTION_FAILED);
    return;
  }
  pc->dtls_srtp.udp_recv = peer_connection_dtls_srtp_recv;
  pc->dtls_srtp.udp_send = peer_connection_dtls_srtp_send;

  agent_create_ice_credential(&pc->agent);
  agent_set_relay_only(&pc->agent, pc->config.ice_relay_only);
  agent_gather_candidate(&pc->agent, NULL, NULL, NULL);  // host地址；relay-only模式跳过
  for (int i = 0; i < sizeof(pc->config.ice_servers) / sizeof(pc->config.ice_servers[0]); ++i) {
    if (pc->config.ice_servers[i].urls) {
      LOGI("ice server: %s", pc->config.ice_servers[i].urls);
      agent_gather_candidate(&pc->agent, pc->config.ice_servers[i].urls, pc->config.ice_servers[i].username, pc->config.ice_servers[i].credential);
    }
  }
}

static const char* peer_connection_create_sdp(PeerConnection* pc, SdpType sdp_type) {
  char* description = (char*)pc->temp_buf;
  memset(pc->temp_buf, 0, sizeof(pc->temp_buf));
  memset(pc->sdp, 0, sizeof(pc->sdp));
  // TODO: check if we have video or audio codecs
  int sdp_audio = (pc->config.audio_codec != CODEC_NONE) && (sdp_type == SDP_TYPE_OFFER || pc->remote_assrc > 0);
  int sdp_video = (pc->config.video_codec != CODEC_NONE) && (sdp_type == SDP_TYPE_OFFER || pc->remote_vssrc > 0);
  /* vision 三轨：video sendonly + mic sendonly + speaker recvonly，全 SAVPF；
   * 平台 parseVisionOffer 要求恰三段且各段方向唯一，普通两段模式不满足。 */
  int sdp_vision = pc->config.separate_audio_tracks && sdp_video && sdp_audio && sdp_type == SDP_TYPE_OFFER;

  if (sdp_vision) {
    sdp_create_vision(pc->sdp);
  } else {
    sdp_create(pc->sdp, sdp_video, sdp_audio, pc->config.datachannel);
  }
  sdp_append(pc->sdp, "a=ice-ufrag:%s", pc->agent.local_ufrag);
  sdp_append(pc->sdp, "a=ice-pwd:%s", pc->agent.local_upwd);
  sdp_append(pc->sdp, "a=fingerprint:sha-256 %s", pc->dtls_srtp.local_fingerprint);
  sdp_append(pc->sdp, peer_connection_dtls_role_setup_value(pc->role));

  if (sdp_vision) {
    sdp_append_h264_sendonly(pc->sdp);
    sdp_append_opus_sendonly(pc->sdp);
    sdp_append_opus_recvonly(pc->sdp);
  } else {
    if (sdp_video) {
      switch (pc->config.video_codec) {
        case CODEC_H264:
          sdp_append_h264(pc->sdp);
          break;
        case CODEC_VP8:
          sdp_append_vp8(pc->sdp);
          break;
        default:
          break;
      }
    }

    if (sdp_audio) {
      switch (pc->config.audio_codec) {
        case CODEC_PCMA:
          sdp_append_pcma(pc->sdp);
          break;
        case CODEC_PCMU:
          sdp_append_pcmu(pc->sdp);
          break;
        case CODEC_OPUS:
          sdp_append_opus(pc->sdp);
        default:
          break;
      }
    }

    if (pc->config.datachannel) {
      sdp_append_datachannel(pc->sdp);
    }
  }

  agent_get_local_description(&pc->agent, description, sizeof(pc->temp_buf));
  sdp_append(pc->sdp, description);

  if (pc->onicecandidate) {
    pc->onicecandidate(pc->sdp, pc->config.user_data);
  }
  return pc->sdp;
}

const char* peer_connection_create_offer(PeerConnection* pc) {
  peer_connection_set_local_description(pc, NULL, SDP_TYPE_OFFER);
  return peer_connection_create_sdp(pc, SDP_TYPE_OFFER);
}

const char* peer_connection_create_answer(PeerConnection* pc) {
  peer_connection_set_local_description(pc, NULL, SDP_TYPE_ANSWER);
  return peer_connection_create_sdp(pc, SDP_TYPE_ANSWER);
}

int peer_connection_send_rtcp_pil(PeerConnection* pc, uint32_t ssrc) {
  uint8_t plibuf[128];
  /* PLI 固定 12 字节；不能用 sizeof(plibuf) 作为明文长度，否则会把缓冲尾部
   * 116 字节零填充一并加密发送，接收端按非法复合包丢弃整个 PLI（真机实测）。 */
  int size = 12;
  /* RTCP 复合包必须经 DTLS-SRTP 的 RTCP 通道加密后发送；原空壳实现（发送被注释）
   * 使接收端永远无法请求关键帧，下行视频错过首帧 IDR 后只能等到会话结束。 */
  if (pc == NULL || ssrc == 0 || pc->state != PEER_CONNECTION_CONNECTED) {
    return -1;
  }
  if (rtcp_get_pli(plibuf, size, ssrc) != size) {
    return -1;
  }
  /* RTCP 头的发送方 SSRC 必须是本端视频 SSRC：SRTP 解包按该字段索引流，
   * 留 0 会让对端认证失败并静默丢弃 PLI（平台 pliCount 恒为 0 实证）。 */
  uint32_t sender_ssrc = htonl(pc->vrtp_encoder.ssrc);
  memcpy(plibuf + 4, &sender_ssrc, sizeof(sender_ssrc));
  dtls_srtp_encrypt_rctp_packet(&pc->dtls_srtp, plibuf, &size);
  if (size <= 0) {
    return -1;
  }
  return agent_send(&pc->agent, plibuf, size);
}

int peer_connection_request_downlink_keyframe(PeerConnection* pc) {
  /* 下行视频关键帧请求：对远端视频 SSRC 发 PLI。远端 SSRC 来自 answer SDP 的
   * a=ssrc 行（peer_connection_set_remote_description 学习）。 */
  if (pc == NULL || pc->remote_vssrc == 0) {
    return -1;
  }
  return peer_connection_send_rtcp_pil(pc, pc->remote_vssrc);
}

uint32_t peer_connection_remote_video_ssrc(PeerConnection* pc) {
  return pc == NULL ? 0 : pc->remote_vssrc;
}

// callbacks
void peer_connection_on_connected(PeerConnection* pc, void (*on_connected)(void* userdata)) {
  pc->on_connected = on_connected;
}

void peer_connection_on_receiver_packet_loss(PeerConnection* pc,
                                             void (*on_receiver_packet_loss)(float fraction_loss, uint32_t total_loss, void* userdata)) {
  pc->on_receiver_packet_loss = on_receiver_packet_loss;
}

void peer_connection_onicecandidate(PeerConnection* pc, void (*onicecandidate)(char* sdp, void* userdata)) {
  pc->onicecandidate = onicecandidate;
}

void peer_connection_oniceconnectionstatechange(PeerConnection* pc,
                                                void (*oniceconnectionstatechange)(PeerConnectionState state, void* userdata)) {
  pc->oniceconnectionstatechange = oniceconnectionstatechange;
}

void peer_connection_ondatachannel(PeerConnection* pc,
                                   void (*onmessage)(char* msg, size_t len, void* userdata, uint16_t sid),
                                   void (*onopen)(void* userdata),
                                   void (*onclose)(void* userdata)) {
  if (pc) {
    sctp_onopen(&pc->sctp, onopen);
    sctp_onclose(&pc->sctp, onclose);
    sctp_onmessage(&pc->sctp, onmessage);
  }
}

int peer_connection_lookup_sid(PeerConnection* pc, const char* label, uint16_t* sid) {
  for (int i = 0; i < pc->sctp.stream_count; i++) {
    if (strncmp(pc->sctp.stream_table[i].label, label, sizeof(pc->sctp.stream_table[i].label)) == 0) {
      *sid = pc->sctp.stream_table[i].sid;
      return 0;
    }
  }
  return -1;  // Not found
}

char* peer_connection_lookup_sid_label(PeerConnection* pc, uint16_t sid) {
  for (int i = 0; i < pc->sctp.stream_count; i++) {
    if (pc->sctp.stream_table[i].sid == sid) {
      return pc->sctp.stream_table[i].label;
    }
  }
  return NULL;  // Not found
}

int peer_connection_add_ice_candidate(PeerConnection* pc, char* candidate) {
  Agent* agent = &pc->agent;
  if (ice_candidate_from_description(&agent->remote_candidates[agent->remote_candidates_count], candidate, candidate + strlen(candidate)) != 0) {
    return -1;
  }

  LOGD("Add candidate: %s", candidate);
  agent->remote_candidates_count++;
  return 0;
}
