#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "agent.h"
#include "base64.h"
#include "ice.h"
#include "ports.h"
#include "socket.h"
#include "stun.h"
#include "utils.h"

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

#define AGENT_POLL_TIMEOUT 1
#define AGENT_CONNCHECK_MAX 1000
#define AGENT_CONNCHECK_PERIOD 100
#define AGENT_STUN_RECV_MAXTIMES 1000
/* STUN srflx 收集加固：ESP-IDF lwip 把 1ms select 向上取整为 2 个 tick（100Hz→20ms），
 * 原 1000 次接收预算实为 20 秒静默阻塞——任一方向丢包（含发送端 sendto ENOMEM）
 * 即超时产出无 srflx 的残缺 offer，且长期占用信令任务。改为有界重传 + 快速失败：
 * 最坏 ≈1.3s，落在应用层 12s 建链超时与 15s 恢复窗口内。 */
#define AGENT_STUN_POLL_MS 50        /* srflx 收包轮询粒度（ms） */
#define AGENT_STUN_ATTEMPT_MS 400    /* 单次事务接收预算（ms） */
#define AGENT_STUN_SEND_ATTEMPTS 3   /* 发送次数上限（含首发，其余为重传） */
#define AGENT_STUN_SEND_RETRY_MS 20  /* 重传/发送失败重试前的等待（ms） */
#define AGENT_TURN_ATTEMPT_MS 700    /* 单次TURN事务响应等待预算（ms） */
#define AGENT_TURN_MAX_ATTEMPTS 3    /* TURN鉴权/绑定事务重试上限 */
#define AGENT_TURN_IO_SIZE (CONFIG_MTU + 4) /* STUN/ChannelData封装缓冲 */

static void agent_turn_reset(Agent* agent);
static int agent_turn_release(Agent* agent);

void agent_clear_candidates(Agent* agent) {
  agent_turn_reset(agent);
  agent->local_candidates_count = 0;
  agent->remote_candidates_count = 0;
  agent->candidate_pairs_num = 0;
}

int agent_create(Agent* agent) {
  int ret;
  if ((ret = udp_socket_open(&agent->udp_sockets[0], AF_INET, 0)) < 0) {
    LOGE("Failed to create UDP socket.");
    return ret;
  }
  LOGI("create IPv4 UDP socket: %d", agent->udp_sockets[0].fd);

#if CONFIG_IPV6
  if ((ret = udp_socket_open(&agent->udp_sockets[1], AF_INET6, 0)) < 0) {
    LOGE("Failed to create IPv6 UDP socket.");
    return ret;
  }
  LOGI("create IPv6 UDP socket: %d", agent->udp_sockets[1].fd);
#endif

  memset(&agent->turn, 0, sizeof(agent->turn));
  agent_clear_candidates(agent);
  memset(agent->remote_ufrag, 0, sizeof(agent->remote_ufrag));
  memset(agent->remote_upwd, 0, sizeof(agent->remote_upwd));
  agent->remote_binding_seen = 0;
  agent->remote_binding_at = 0;
  return 0;
}

void agent_destroy(Agent* agent) {
  if (agent->turn.enabled && agent->turn.allocated) {
    /* 尽力同步释放TURN分配，避免同一NAT五元组后续呼叫收到437或占用中继端口。 */
    (void)agent_turn_release(agent);
  }
  agent_turn_reset(agent);
  if (agent->udp_sockets[0].fd > 0) {
    udp_socket_close(&agent->udp_sockets[0]);
  }

#if CONFIG_IPV6
  if (agent->udp_sockets[1].fd > 0) {
    udp_socket_close(&agent->udp_sockets[1]);
  }
#endif
}

/* 单次收包：以 poll_ms 为 select 超时等待任一 UDP socket 可读。
 * 返回 >0 为收到的字节数，0 为超时，<0 为 select 错误。 */
static int agent_socket_recv_raw(Agent* agent, Address* addr, uint8_t* buf, int len, int poll_ms) {
  int ret = -1;
  int i = 0;
  int maxfd = -1;
  fd_set rfds;
  struct timeval tv;
  int addr_type[] = {
    AF_INET,
#if CONFIG_IPV6
    AF_INET6,
#endif
  };

  tv.tv_sec = 0;
  tv.tv_usec = poll_ms * 1000;
  FD_ZERO(&rfds);

  for (i = 0; i < sizeof(addr_type) / sizeof(addr_type[0]); i++) {
    if (agent->udp_sockets[i].fd > maxfd) {
      maxfd = agent->udp_sockets[i].fd;
    }
    if (agent->udp_sockets[i].fd >= 0) {
      FD_SET(agent->udp_sockets[i].fd, &rfds);
    }
  }

  ret = select(maxfd + 1, &rfds, NULL, NULL, &tv);
  if (ret < 0) {
    LOGE("select error");
  } else if (ret == 0) {
    // timeout
  } else {
    for (i = 0; i < 2; i++) {
      if (FD_ISSET(agent->udp_sockets[i].fd, &rfds)) {
        memset(buf, 0, len);
        ret = udp_socket_recvfrom(&agent->udp_sockets[i], addr, buf, len);
        break;
      }
    }
  }

  return ret;
}

static int agent_socket_recv_attempts(Agent* agent, Address* addr, uint8_t* buf, int len, int maxtimes) {
  int ret = -1;
  int i = 0;
  for (i = 0; i < maxtimes; i++) {
    if ((ret = agent_socket_recv_raw(agent, addr, buf, len, AGENT_POLL_TIMEOUT)) != 0) {
      break;
    }
  }
  return ret;
}

/* 按截止时刻（epoch ms）收包：以 poll_ms 粒度轮询到 deadline_ms，收到数据或出错
 * 立即返回，到点仍未收到返回 0。用 ports_get_epoch_time() 的 ms 预算判断是否继续，
 * 不依赖 select 超时被 tick 取整后的实际轮数（1ms→20ms 即其失真来源）。 */
static int agent_socket_recv_until(Agent* agent, Address* addr, uint8_t* buf, int len, int poll_ms, uint32_t deadline_ms) {
  int ret;
  do {
    ret = agent_socket_recv_raw(agent, addr, buf, len, poll_ms);
    if (ret != 0) {
      break;
    }
  } while ((int32_t)(deadline_ms - ports_get_epoch_time()) > 0);
  return ret;
}

static int agent_socket_send(Agent* agent, Address* addr, const uint8_t* buf, int len) {
  switch (addr->family) {
    case AF_INET6:
      return udp_socket_sendto(&agent->udp_sockets[1], addr, buf, len);
    case AF_INET:
    default:
      return udp_socket_sendto(&agent->udp_sockets[0], addr, buf, len);
  }
  return -1;
}


/* agent_turn_reset 释放TURN临时缓冲并清空分配状态；不清外部UDP socket。 */
static void agent_turn_reset(Agent* agent) {
  if (agent->turn.io_buf != NULL) {
    free(agent->turn.io_buf);
  }
  memset(&agent->turn, 0, sizeof(agent->turn));
}

void agent_set_relay_only(Agent* agent, int enabled) {
  if (agent != NULL) {
    agent->turn.relay_only = enabled ? 1 : 0;
  }
}

static int agent_turn_copy_text(char* dst, size_t cap, const char* src) {
  if (dst == NULL || cap == 0 || src == NULL) {
    return -1;
  }
  const size_t len = strlen(src);
  if (len == 0 || len >= cap) {
    return -1;
  }
  memcpy(dst, src, len + 1);
  return 0;
}

static int agent_turn_add_auth(Agent* agent, StunMessage* msg) {
  if (stun_msg_write_attr(msg, STUN_ATTR_TYPE_USERNAME,
                          (uint16_t)strlen(agent->turn.username), agent->turn.username) != 0 ||
      stun_msg_write_attr(msg, STUN_ATTR_TYPE_REALM,
                          (uint16_t)strlen(agent->turn.realm), agent->turn.realm) != 0 ||
      stun_msg_write_attr(msg, STUN_ATTR_TYPE_NONCE,
                          (uint16_t)strlen(agent->turn.nonce), agent->turn.nonce) != 0) {
    return -1;
  }
  return 0;
}

static void agent_turn_update_nonce(Agent* agent, const StunMessage* resp) {
  if (resp->realm[0] != '\0') {
    agent_turn_copy_text(agent->turn.realm, sizeof(agent->turn.realm), resp->realm);
  }
  if (resp->nonce[0] != '\0') {
    agent_turn_copy_text(agent->turn.nonce, sizeof(agent->turn.nonce), resp->nonce);
  }
}

static int agent_turn_send_request(Agent* agent, StunMessage* req, StunMessage* resp) {
  StunHeader* req_header = (StunHeader*)req->buf;
  if (agent_socket_send(agent, &agent->turn.server_addr, req->buf, (int)req->size) < 0) {
    return -1;
  }
  uint32_t deadline = ports_get_epoch_time() + AGENT_TURN_ATTEMPT_MS;
  uint8_t raw[STUN_ATTR_BUF_SIZE];
  while ((int32_t)(deadline - ports_get_epoch_time()) > 0) {
    Address from;
    int n = agent_socket_recv_until(agent, &from, raw, sizeof(raw), 20, deadline);
    if (n < 0) {
      return -1;
    }
    if (n == 0) {
      continue;
    }
    if ((size_t)n < sizeof(StunHeader) || n > (int)sizeof(raw) || stun_probe(raw, (size_t)n) != 0) {
      continue;
    }
    StunHeader* got = (StunHeader*)raw;
    if (memcmp(got->transaction_id, req_header->transaction_id,
               sizeof(req_header->transaction_id)) != 0) {
      continue;
    }
    memset(resp, 0, sizeof(*resp));
    memcpy(resp->buf, raw, (size_t)n);
    resp->size = (size_t)n;
    stun_parse_msg_buf(resp);
    return 0;
  }
  return -1;
}

/* agent_turn_release 发送带LIFETIME=0的Refresh删除当前分配；失败由调用方清理本地。 */
static int agent_turn_release(Agent* agent) {
  if (agent == NULL || !agent->turn.enabled || !agent->turn.allocated) {
    return 0;
  }
  for (int attempt = 0; attempt < 2; attempt++) {
    StunMessage req;
    StunMessage resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    uint32_t zero_lifetime = 0;
    stun_msg_create(&req, STUN_METHOD_REFRESH);
    if (stun_msg_write_attr(&req, STUN_ATTR_TYPE_LIFETIME, 4,
                            (char*)&zero_lifetime) != 0 ||
        agent_turn_add_auth(agent, &req) != 0 ||
        stun_msg_finish(&req, STUN_CREDENTIAL_LONG_TERM, agent->turn.credential,
                        strlen(agent->turn.credential)) != 0) {
      return -1;
    }
    if (agent_turn_send_request(agent, &req, &resp) != 0) {
      return -1;
    }
    if (resp.stunclass == STUN_CLASS_RESPONSE && resp.stunmethod == STUN_METHOD_REFRESH) {
      agent->turn.allocated = 0;
      return 0;
    }
    if (resp.stunclass == STUN_CLASS_ERROR) {
      agent_turn_update_nonce(agent, &resp);
      if (resp.error_code == 438 || resp.error_code == 401) {
        continue;
      }
    }
    return -1;
  }
  return -1;
}

static int agent_turn_write_xor_peer(Agent* agent, StunMessage* msg, const Address* peer) {
  uint8_t value[20];
  uint8_t mask[16];
  memset(value, 0, sizeof(value));
  memset(mask, 0, sizeof(mask));
  uint32_t magic = htonl(MAGIC_COOKIE);
  StunHeader* header = (StunHeader*)msg->buf;
  memcpy(mask, &magic, sizeof(magic));
  memcpy(mask + 4, header->transaction_id, sizeof(header->transaction_id));
  int len = stun_set_mapped_address((char*)value, mask, (Address*)peer);
  if (len <= 0) {
    return -1;
  }
  return stun_msg_write_attr(msg, STUN_ATTR_TYPE_XOR_PEER_ADDRESS, (uint16_t)len, (char*)value);
}

/* agent_turn_allocate 完成 Allocate 鉴权与分配，仅把 relay 地址作为本地候选加入。 */
static int agent_turn_allocate(Agent* agent, const Address* serv_addr, const char* username, const char* credential) {
  if (agent == NULL || serv_addr == NULL || username == NULL || credential == NULL) {
    return -1;
  }
  if (agent->turn.io_buf == NULL) {
    agent->turn.io_buf = (uint8_t*)malloc(AGENT_TURN_IO_SIZE);
    if (agent->turn.io_buf == NULL) {
      return -1;
    }
  }
  if (agent_turn_copy_text(agent->turn.username, sizeof(agent->turn.username), username) != 0 ||
      agent_turn_copy_text(agent->turn.credential, sizeof(agent->turn.credential), credential) != 0) {
    return -1;
  }
  agent->turn.enabled = 1;
  agent->turn.allocated = 0;
  agent->turn.channel_ready = 0;
  agent->turn.realm[0] = '\0';
  agent->turn.nonce[0] = '\0';
  memcpy(&agent->turn.server_addr, serv_addr, sizeof(Address));

  const uint8_t transport[4] = {17, 0, 0, 0};
  Address relay_addr;
  memset(&relay_addr, 0, sizeof(relay_addr));
  uint32_t granted_lifetime = 0;
  StunMessage req;
  StunMessage resp;
  int got_challenge = 0;
  int reopened_socket = 0;

  /* 首次不带凭据请求触发标准401，获取服务器 realm/nonce。 */
  for (int attempt = 0; attempt < AGENT_TURN_MAX_ATTEMPTS && !got_challenge; attempt++) {
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    stun_msg_create(&req, STUN_METHOD_ALLOCATE);
    if (stun_msg_write_attr(&req, STUN_ATTR_TYPE_REQUESTED_TRANSPORT, 4, (char*)transport) != 0) {
      return -1;
    }
    if (agent_turn_send_request(agent, &req, &resp) != 0) {
      continue;
    }
    if (resp.stunclass == STUN_CLASS_ERROR) {
      agent_turn_update_nonce(agent, &resp);
      if (agent->turn.realm[0] != '\0' && agent->turn.nonce[0] != '\0') {
        got_challenge = 1;
      }
    } else if (resp.stunclass == STUN_CLASS_RESPONSE && resp.stunmethod == STUN_METHOD_ALLOCATE) {
      memcpy(&relay_addr, &resp.relayed_addr, sizeof(relay_addr));
      granted_lifetime = resp.lifetime != 0 ? resp.lifetime : 600;
      break;
    }
  }
  if (!got_challenge && relay_addr.family == 0) {
    LOGW("TURN allocate challenge failed");
    return -1;
  }

  if (got_challenge) {
    for (int attempt = 0; attempt < AGENT_TURN_MAX_ATTEMPTS; attempt++) {
      memset(&req, 0, sizeof(req));
      memset(&resp, 0, sizeof(resp));
      stun_msg_create(&req, STUN_METHOD_ALLOCATE);
      if (stun_msg_write_attr(&req, STUN_ATTR_TYPE_REQUESTED_TRANSPORT, 4, (char*)transport) != 0 ||
          agent_turn_add_auth(agent, &req) != 0) {
        return -1;
      }
      if (stun_msg_finish(&req, STUN_CREDENTIAL_LONG_TERM, agent->turn.credential,
                          strlen(agent->turn.credential)) != 0) {
        return -1;
      }
      if (agent_turn_send_request(agent, &req, &resp) != 0) {
        continue;
      }
      if (resp.stunclass == STUN_CLASS_RESPONSE && resp.stunmethod == STUN_METHOD_ALLOCATE) {
        memcpy(&relay_addr, &resp.relayed_addr, sizeof(relay_addr));
        granted_lifetime = resp.lifetime != 0 ? resp.lifetime : 600;
        break;
      }
      if (resp.stunclass == STUN_CLASS_ERROR) {
        LOGW("TURN allocate error code=%u", (unsigned)resp.error_code);
        agent_turn_update_nonce(agent, &resp);
        if (resp.error_code == 438) {
          continue;
        }
        if (resp.error_code == 437 && agent->turn.relay_only && !reopened_socket) {
          /* 上一分配未释放或NAT复用同一5元组时换一个本地UDP端口重新申请。 */
          reopened_socket = 1;
          udp_socket_close(&agent->udp_sockets[0]);
          if (udp_socket_open(&agent->udp_sockets[0], AF_INET, 0) != 0) {
            LOGW("TURN retry socket reopen failed");
            return -1;
          }
          continue;
        }
        return -1;
      }
    }
  }

  if (relay_addr.family == 0 || relay_addr.port == 0 ||
      agent->local_candidates_count >= AGENT_MAX_CANDIDATES) {
    LOGW("TURN allocate failed relay family=%u port=%u", (unsigned)relay_addr.family,
         (unsigned)relay_addr.port);
    return -1;
  }

  IceCandidate* candidate = &agent->local_candidates[agent->local_candidates_count];
  ice_candidate_create(candidate, agent->local_candidates_count, ICE_CANDIDATE_TYPE_RELAY, &relay_addr);
  memcpy(&candidate->raddr, serv_addr, sizeof(Address));
  agent->local_candidates_count++;
  memcpy(&agent->turn.relay_addr, &relay_addr, sizeof(Address));
  agent->turn.lifetime = granted_lifetime;
  agent->turn.allocated_at = ports_get_epoch_time();
  agent->turn.allocated = 1;
  agent->turn.channel_ready = 0;
  memset(&agent->turn.channel_peer, 0, sizeof(agent->turn.channel_peer));
  char relay_text[ADDRSTRLEN] = {0};
  addr_to_string(&relay_addr, relay_text, sizeof(relay_text));
  LOGW("TURN relay allocated %s:%u lifetime=%u", relay_text, (unsigned)relay_addr.port,
       (unsigned)granted_lifetime);
  return 0;
}

static int agent_turn_channel_bind(Agent* agent, const Address* peer_addr) {
  for (int attempt = 0; attempt < AGENT_TURN_MAX_ATTEMPTS; attempt++) {
    StunMessage req;
    StunMessage resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    stun_msg_create(&req, STUN_METHOD_CHANNEL_BIND);
    uint8_t channel_value[4] = {0};
    channel_value[0] = (uint8_t)((AGENT_TURN_CHANNEL >> 8) & 0xFF);
    channel_value[1] = (uint8_t)(AGENT_TURN_CHANNEL & 0xFF);
    if (stun_msg_write_attr(&req, STUN_ATTR_TYPE_CHANNEL_NUMBER, 4, (char*)channel_value) != 0 ||
        agent_turn_write_xor_peer(agent, &req, peer_addr) != 0 ||
        agent_turn_add_auth(agent, &req) != 0 ||
        stun_msg_finish(&req, STUN_CREDENTIAL_LONG_TERM, agent->turn.credential,
                        strlen(agent->turn.credential)) != 0) {
      return -1;
    }
    if (agent_turn_send_request(agent, &req, &resp) != 0) {
      continue;
    }
    if (resp.stunclass == STUN_CLASS_RESPONSE && resp.stunmethod == STUN_METHOD_CHANNEL_BIND) {
      return 0;
    }
    if (resp.stunclass == STUN_CLASS_ERROR) {
      LOGW("TURN channel bind error code=%u", (unsigned)resp.error_code);
      agent_turn_update_nonce(agent, &resp);
      if (resp.error_code == 438) {
        continue;
      }
      return -1;
    }
  }
  LOGW("TURN channel bind timeout");
  return -1;
}

/* agent_turn_ensure_peer 在首次向远端候选发送前完成通道绑定并缓存映射。 */
static int agent_turn_ensure_peer(Agent* agent, const Address* peer_addr) {
  if (!agent->turn.enabled) {
    return 0;
  }
  if (!agent->turn.allocated) {
    return -1;
  }
  if (agent->turn.channel_ready && addr_equal(&agent->turn.channel_peer, peer_addr)) {
    return 0;
  }
  if (agent_turn_channel_bind(agent, peer_addr) != 0) {
    return -1;
  }
  memcpy(&agent->turn.channel_peer, peer_addr, sizeof(Address));
  agent->turn.channel_ready = 1;
  char peer_text[ADDRSTRLEN] = {0};
  addr_to_string(peer_addr, peer_text, sizeof(peer_text));
  LOGW("TURN channel bound peer=%s:%u", peer_text, (unsigned)peer_addr->port);
  return 0;
}

static int agent_turn_should_relay(Agent* agent) {
  if (!agent->turn.allocated) {
    return 0;
  }
  if (agent->turn.relay_only) {
    return 1;
  }
  return agent->nominated_pair != NULL && agent->nominated_pair->local != NULL &&
         agent->nominated_pair->local->type == ICE_CANDIDATE_TYPE_RELAY;
}

static int agent_peer_send(Agent* agent, const Address* addr, const uint8_t* buf, int len) {
  if (!agent_turn_should_relay(agent)) {
    return agent_socket_send(agent, (Address*)addr, buf, len);
  }
  if (len < 0 || len + 4 > AGENT_TURN_IO_SIZE || agent->turn.io_buf == NULL) {
    LOGW("TURN send too large len=%d cap=%d", len, (int)AGENT_TURN_IO_SIZE);
    return -1;
  }
  if (agent_turn_ensure_peer(agent, addr) != 0) {
    return -1;
  }
  uint8_t* out = agent->turn.io_buf;
  out[0] = (uint8_t)((AGENT_TURN_CHANNEL >> 8) & 0xFF);
  out[1] = (uint8_t)(AGENT_TURN_CHANNEL & 0xFF);
  out[2] = (uint8_t)((len >> 8) & 0xFF);
  out[3] = (uint8_t)(len & 0xFF);
  memcpy(out + 4, buf, (size_t)len);
  int ret = agent_socket_send(agent, &agent->turn.server_addr, out, len + 4);
  if (ret < 0) {
    return ret;
  }
  return len;
}

/* agent_socket_recv 对TURN客户端解封ChannelData；控制响应由TURN事务函数直接读取。 */
static int agent_socket_recv(Agent* agent, Address* addr, uint8_t* buf, int len, int poll_ms) {
  if (!agent->turn.enabled || !agent->turn.allocated || agent->turn.io_buf == NULL) {
    return agent_socket_recv_raw(agent, addr, buf, len, poll_ms);
  }
  Address from;
  memset(&from, 0, sizeof(from));
  int n = agent_socket_recv_raw(agent, &from, agent->turn.io_buf, AGENT_TURN_IO_SIZE, poll_ms);
  if (n <= 0) {
    return n;
  }
  uint8_t* raw = agent->turn.io_buf;
  if (raw[0] >= 0x40 && raw[0] <= 0x7F) {
    /* ChannelData: 2字节通道号 + 2字节长度 + 原始对端报文。 */
    uint16_t channel = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
    uint16_t payload_len = (uint16_t)(((uint16_t)raw[2] << 8) | raw[3]);
    if (channel != AGENT_TURN_CHANNEL || n < 4 || payload_len > (uint16_t)(n - 4) ||
        payload_len > (uint16_t)len) {
      return 0;
    }
    memcpy(buf, raw + 4, payload_len);
    if (addr != NULL) {
      memcpy(addr, &agent->turn.channel_peer, sizeof(Address));
    }
    return (int)payload_len;
  }
  if (stun_probe(raw, (size_t)n) == 0) {
    /* TURN控制响应/数据指示不交给PeerConnection STUN状态机。 */
    return 0;
  }
  if (n > len) {
    n = len;
  }
  memcpy(buf, raw, (size_t)n);
  if (addr != NULL) {
    memcpy(addr, &from, sizeof(Address));
  }
  return n;
}

static int agent_create_host_addr(Agent* agent) {
  int i, j;
  const char* iface_prefx[] = {CONFIG_IFACE_PREFIX};
  IceCandidate* ice_candidate;
  int addr_type[] = {
    AF_INET,
#if CONFIG_IPV6
    AF_INET6,
#endif
  };

  for (i = 0; i < sizeof(addr_type) / sizeof(addr_type[0]); i++) {
    for (j = 0; j < sizeof(iface_prefx) / sizeof(iface_prefx[0]); j++) {
      ice_candidate = agent->local_candidates + agent->local_candidates_count;
      // only copy port and family to addr of ice candidate
      ice_candidate_create(ice_candidate, agent->local_candidates_count, ICE_CANDIDATE_TYPE_HOST,
                           &agent->udp_sockets[i].bind_addr);
      // if resolve host addr, add to local candidate
      if (ports_get_host_addr(&ice_candidate->addr, iface_prefx[j])) {
        agent->local_candidates_count++;
      }
    }
  }

  return 0;
}

/* STUN srflx 地址收集：发送与等待响应放进同一有界重试循环。
 * 发送失败（如 lwip TX 队列满 ENOMEM）等 AGENT_STUN_SEND_RETRY_MS 后重发；
 * 单次事务等待 AGENT_STUN_ATTEMPT_MS 无响应即重传；AGENT_STUN_SEND_ATTEMPTS
 * 次（含首发）仍失败则放弃并记录总耗时——不再让单次丢包静默阻塞 20 秒，
 * 保证 offer 生成落回建链超时与恢复窗口之内。 */
static int agent_create_stun_addr(Agent* agent, Address* serv_addr) {
  int ret = -1;
  int attempt;
  Address bind_addr;
  StunMessage send_msg;
  StunMessage recv_msg;
  uint32_t start_ms = ports_get_epoch_time();
  memset(&send_msg, 0, sizeof(send_msg));
  memset(&recv_msg, 0, sizeof(recv_msg));

  stun_msg_create(&send_msg, STUN_CLASS_REQUEST | STUN_METHOD_BINDING);

  for (attempt = 0; attempt < AGENT_STUN_SEND_ATTEMPTS; attempt++) {
    if (attempt > 0) {
      ports_sleep_ms(AGENT_STUN_SEND_RETRY_MS);
    }

    ret = agent_socket_send(agent, serv_addr, send_msg.buf, send_msg.size);
    if (ret < 0) {
      LOGE("Failed to send STUN Binding Request (attempt %d/%d).", attempt + 1, AGENT_STUN_SEND_ATTEMPTS);
      continue;
    }

    ret = agent_socket_recv_until(agent, NULL, recv_msg.buf, sizeof(recv_msg.buf), AGENT_STUN_POLL_MS,
                                  ports_get_epoch_time() + AGENT_STUN_ATTEMPT_MS);
    if (ret > 0) {
      stun_parse_msg_buf(&recv_msg);
      memcpy(&bind_addr, &recv_msg.mapped_addr, sizeof(Address));
      IceCandidate* ice_candidate = agent->local_candidates + agent->local_candidates_count;
      ice_candidate_create(ice_candidate, agent->local_candidates_count++, ICE_CANDIDATE_TYPE_SRFLX, &bind_addr);
      return ret;
    }
  }

  LOGW("STUN srflx gather failed after %ums (attempts=%d last_ret=%d)",
       (unsigned)(ports_get_epoch_time() - start_ms), AGENT_STUN_SEND_ATTEMPTS, ret);
  return ret;
}

void agent_gather_candidate(Agent* agent, const char* urls, const char* username, const char* credential) {
  char* pos;
  int port;
  char hostname[64];
  char addr_string[ADDRSTRLEN];
  int i;
  int addr_type[1] = {AF_INET};  // ipv6 no need stun
  Address resolved_addr;
  memset(hostname, 0, sizeof(hostname));

  if (urls == NULL) {
    if (!agent->turn.relay_only) {
      agent_create_host_addr(agent);
    }
    return;
  }

  if ((pos = strstr(urls + 5, ":")) == NULL) {
    LOGE("Invalid URL");
    return;
  }

  port = atoi(pos + 1);
  printf("port => %s\n", pos + 1);
  if (port <= 0) {
    LOGE("Cannot parse port");
    return;
  }

  snprintf(hostname, pos - urls - 5 + 1, "%s", urls + 5);

  for (i = 0; i < sizeof(addr_type) / sizeof(addr_type[0]); i++) {
    if (ports_resolve_addr(hostname, &resolved_addr) == 0) {
      addr_set_port(&resolved_addr, port);
      addr_to_string(&resolved_addr, addr_string, sizeof(addr_string));
      LOGI("Resolved stun/turn server %s:%d", addr_string, port);

      if (strncmp(urls, "stun:", 5) == 0) {
        LOGD("Create stun addr");
        /* 收集结果与耗时用 WARN 级输出：WARN 构建下 INFO/DEBUG 全部编掉，
         * 无 srflx 的 offer 此前无任何可见证据（定位困难主因）。 */
        uint32_t gather_start_ms = ports_get_epoch_time();
        int ret = agent_create_stun_addr(agent, &resolved_addr);
        LOGW("STUN srflx gather %s: %s:%d ret=%d candidates=%d elapsed=%ums", ret > 0 ? "ok" : "failed",
             addr_string, port, ret, agent->local_candidates_count,
             (unsigned)(ports_get_epoch_time() - gather_start_ms));
      } else if (strncmp(urls, "turn:", 5) == 0) {
        if (agent_turn_allocate(agent, &resolved_addr, username, credential) != 0) {
          LOGW("TURN gather failed server=%s:%d", addr_string, port);
        }
      }
    }
  }
}

void agent_create_ice_credential(Agent* agent) {
  memset(agent->local_ufrag, 0, sizeof(agent->local_ufrag));
  memset(agent->local_upwd, 0, sizeof(agent->local_upwd));

  utils_random_string(agent->local_ufrag, 4);
  utils_random_string(agent->local_upwd, 24);
}

void agent_get_local_description(Agent* agent, char* description, int length) {
  for (int i = 0; i < agent->local_candidates_count; i++) {
    ice_candidate_to_description(&agent->local_candidates[i], description + strlen(description), length - strlen(description));
  }

  // remove last \n
  description[strlen(description)] = '\0';
  LOGD("local description:\n%s", description);
}

int agent_send(Agent* agent, const uint8_t* buf, int len) {
  return agent_peer_send(agent, &agent->nominated_pair->remote->addr, buf, len);
}

static void agent_create_binding_response(Agent* agent, StunMessage* msg, Address* addr) {
  int size = 0;
  char username[584];
  char mapped_address[32];
  uint8_t mask[16];
  StunHeader* header;
  stun_msg_create(msg, STUN_CLASS_RESPONSE | STUN_METHOD_BINDING);
  header = (StunHeader*)msg->buf;
  memcpy(header->transaction_id, agent->transaction_id, sizeof(header->transaction_id));
  snprintf(username, sizeof(username), "%s:%s", agent->local_ufrag, agent->remote_ufrag);
  *((uint32_t*)mask) = htonl(MAGIC_COOKIE);
  memcpy(mask + 4, agent->transaction_id, sizeof(agent->transaction_id));
  size = stun_set_mapped_address(mapped_address, mask, addr);
  stun_msg_write_attr(msg, STUN_ATTR_TYPE_XOR_MAPPED_ADDRESS, size, mapped_address);
  stun_msg_write_attr(msg, STUN_ATTR_TYPE_USERNAME, strlen(username), username);
  stun_msg_finish(msg, STUN_CREDENTIAL_SHORT_TERM, agent->local_upwd, strlen(agent->local_upwd));
}

static void agent_create_binding_request(Agent* agent, StunMessage* msg) {
  uint64_t tie_breaker = 0;  // always be controlled
  // send binding request
  stun_msg_create(msg, STUN_CLASS_REQUEST | STUN_METHOD_BINDING);
  char username[584];
  memset(username, 0, sizeof(username));
  snprintf(username, sizeof(username), "%s:%s", agent->remote_ufrag, agent->local_ufrag);
  stun_msg_write_attr(msg, STUN_ATTR_TYPE_USERNAME, strlen(username), username);
  stun_msg_write_attr(msg, STUN_ATTR_TYPE_PRIORITY, 4, (char*)&agent->nominated_pair->priority);
  if (agent->mode == AGENT_MODE_CONTROLLING) {
    stun_msg_write_attr(msg, STUN_ATTR_TYPE_USE_CANDIDATE, 0, NULL);
    stun_msg_write_attr(msg, STUN_ATTR_TYPE_ICE_CONTROLLING, 8, (char*)&tie_breaker);
  } else {
    stun_msg_write_attr(msg, STUN_ATTR_TYPE_ICE_CONTROLLED, 8, (char*)&tie_breaker);
  }
  stun_msg_finish(msg, STUN_CREDENTIAL_SHORT_TERM, agent->remote_upwd, strlen(agent->remote_upwd));
}

int agent_send_binding_request(Agent* agent) {
  StunMessage msg;
  StunHeader* header;
  int ret;

  if (agent->nominated_pair == NULL) {
    return -1;
  }

  /* 每次实际发出的 binding request 记一条，用于区分首包与 1s 重发。 */
  PEER_CONN_TRACE("ice_check");
  memset(&msg, 0, sizeof(msg));
  agent_create_binding_request(agent, &msg);
  uint32_t sent_at = ports_get_epoch_time();
  const int was_pending = agent->binding_request_pending;
  agent->binding_request_sent_time = sent_at;
  if (!was_pending) {
    /* 新事务首次发送才重置超时起点；重试只更新交易与最近发送时间。 */
    agent->binding_request_started_time = sent_at;
  }
  header = (StunHeader*)msg.buf;
  memcpy(agent->binding_request_transaction_id, header->transaction_id,
         sizeof(agent->binding_request_transaction_id));
  agent->binding_request_pending = 1;
  ret = agent_peer_send(agent, &agent->nominated_pair->remote->addr, msg.buf, (int)msg.size);
  return ret;
}

void agent_process_stun_request(Agent* agent, StunMessage* stun_msg, Address* addr) {
  StunMessage msg;
  StunHeader* header;
  switch (stun_msg->stunmethod) {
    case STUN_METHOD_BINDING:
      /* 记录首次收到的对端 binding request：平台收到我方 USE-CANDIDATE 后
       * 会发起触发检查，该请求到达即表示平台已开始确认该候选对，DTLS
       * 传输随之就绪；peer_connection 的门控以此作为放行依据。 */
      if (!agent->remote_binding_seen) {
        agent->remote_binding_seen = 1;
        agent->remote_binding_at = ports_get_epoch_time();
      }
      if (stun_msg_is_valid(stun_msg->buf, stun_msg->size, agent->local_upwd) == 0) {
        header = (StunHeader*)stun_msg->buf;
        memcpy(agent->transaction_id, header->transaction_id, sizeof(header->transaction_id));
        agent_create_binding_response(agent, &msg, addr);
        agent_peer_send(agent, addr, msg.buf, (int)msg.size);
      } else if (stun_msg->username[0] == '\0') {
        // 对端 ICE-lite 的连接保活是无可凭据的简单 binding request；
        // 不回应会让对端 DisconnectedTimeout 判链路断开（长稳会话断链根因），
        // 按 RFC 8445 保活语义直接回应映地址。
        header = (StunHeader*)stun_msg->buf;
        memcpy(agent->transaction_id, header->transaction_id, sizeof(header->transaction_id));
        agent_create_binding_response(agent, &msg, addr);
        agent_peer_send(agent, addr, msg.buf, (int)msg.size);
      }
      break;
    default:
      break;
  }
}

void agent_process_stun_response(Agent* agent, StunMessage* stun_msg) {
  switch (stun_msg->stunmethod) {
    case STUN_METHOD_BINDING:
      if (stun_msg_is_valid(stun_msg->buf, stun_msg->size, agent->remote_upwd) == 0 &&
          agent->binding_request_pending &&
          memcmp(((StunHeader*)stun_msg->buf)->transaction_id,
                 agent->binding_request_transaction_id,
                 sizeof(agent->binding_request_transaction_id)) == 0) {
        agent->nominated_pair->state = ICE_CANDIDATE_STATE_SUCCEEDED;
        agent->binding_request_pending = 0;
      }
      break;
    default:
      break;
  }
}

int agent_recv(Agent* agent, uint8_t* buf, int len) {
  int ret = -1;
  StunMessage stun_msg;
  Address addr;
  if ((ret = agent_socket_recv(agent, &addr, buf, len, AGENT_POLL_TIMEOUT)) > 0 && stun_probe(buf, len) == 0) {
    memcpy(stun_msg.buf, buf, ret);
    stun_msg.size = ret;
    stun_parse_msg_buf(&stun_msg);
    switch (stun_msg.stunclass) {
      case STUN_CLASS_REQUEST:
        agent_process_stun_request(agent, &stun_msg, &addr);
        break;
      case STUN_CLASS_RESPONSE:
        agent_process_stun_response(agent, &stun_msg);
        break;
      case STUN_CLASS_ERROR:
        break;
      default:
        break;
    }
    ret = 0;
  }
  return ret;
}

void agent_set_remote_description(Agent* agent, char* description) {
  /*
  a=ice-ufrag:Iexb
  a=ice-pwd:IexbSoY7JulyMbjKwISsG9
  a=candidate:1 1 UDP 1 36.231.28.50 38143 typ srflx
  */
  int i;

  LOGD("Set remote description:\n%s", description);

  char* line_start = description;
  char* line_end = NULL;

  while ((line_end = strstr(line_start, "\r\n")) != NULL) {
    if (strncmp(line_start, "a=ice-ufrag:", strlen("a=ice-ufrag:")) == 0) {
      strncpy(agent->remote_ufrag, line_start + strlen("a=ice-ufrag:"), line_end - line_start - strlen("a=ice-ufrag:"));

    } else if (strncmp(line_start, "a=ice-pwd:", strlen("a=ice-pwd:")) == 0) {
      strncpy(agent->remote_upwd, line_start + strlen("a=ice-pwd:"), line_end - line_start - strlen("a=ice-pwd:"));

    } else if (strncmp(line_start, "a=candidate:", strlen("a=candidate:")) == 0) {
      if (ice_candidate_from_description(&agent->remote_candidates[agent->remote_candidates_count], line_start, line_end) == 0) {
        for (i = 0; i < agent->remote_candidates_count; i++) {
          if (strcmp(agent->remote_candidates[i].foundation, agent->remote_candidates[agent->remote_candidates_count].foundation) == 0) {
            break;
          }
        }
        if (i == agent->remote_candidates_count) {
          agent->remote_candidates_count++;
        }
      }
    }

    line_start = line_end + 2;
  }

  LOGD("remote ufrag: %s", agent->remote_ufrag);
  LOGD("remote upwd: %s", agent->remote_upwd);
}

void agent_update_candidate_pairs(Agent* agent) {
  int i, j;
  char local_addr_string[ADDRSTRLEN];
  char remote_addr_string[ADDRSTRLEN];
  int candidate_pairs_num = agent->candidate_pairs_num;
  // Please set gather candidates before set remote description
  agent->candidate_pairs_num = 0;
  for (i = 0; i < agent->local_candidates_count; i++) {
    for (j = 0; j < agent->remote_candidates_count; j++) {
      if (agent->local_candidates[i].addr.family == agent->remote_candidates[j].addr.family) {
        agent->candidate_pairs[agent->candidate_pairs_num].local = &agent->local_candidates[i];
        agent->candidate_pairs[agent->candidate_pairs_num].remote = &agent->remote_candidates[j];
        agent->candidate_pairs[agent->candidate_pairs_num].priority = agent->local_candidates[i].priority + agent->remote_candidates[j].priority;
        agent->candidate_pairs[agent->candidate_pairs_num].state = ICE_CANDIDATE_STATE_FROZEN;
        agent->candidate_pairs_num++;
      }
    }
  }

  if (candidate_pairs_num != agent->candidate_pairs_num) {
    LOGI("candidate pairs num %d:", agent->candidate_pairs_num);
    for (i = 0; i < agent->candidate_pairs_num; i++) {
      addr_to_string(&agent->candidate_pairs[i].local->addr, local_addr_string, sizeof(local_addr_string));
      addr_to_string(&agent->candidate_pairs[i].remote->addr, remote_addr_string, sizeof(remote_addr_string));
      LOGI("[%d] %s > %s", i, local_addr_string, remote_addr_string);
    }
  }
}

int agent_connectivity_check(Agent* agent, uint8_t* early_payload, int early_payload_cap) {
  char addr_string[ADDRSTRLEN];
  uint8_t buf[1400];

  if (agent_select_candidate_pair(agent) < 0) {
    agent_update_candidate_pairs(agent);
    return -1;
  }
  if (agent->nominated_pair->state != ICE_CANDIDATE_STATE_INPROGRESS) {
    LOGI("nominated pair is not in progress");
    return -1;
  }

  if (agent->nominated_pair->conncheck % AGENT_CONNCHECK_PERIOD == 0) {
    addr_to_string(&agent->nominated_pair->remote->addr, addr_string, sizeof(addr_string));
    LOGD("send binding request to remote ip: %s, port: %d", addr_string, agent->nominated_pair->remote->addr.port);
    agent_send_binding_request(agent);
  }

  int payload_len = agent_recv(agent, buf, sizeof(buf));
  if (payload_len > 0 && early_payload != NULL && payload_len <= early_payload_cap) {
    /* DTLS首包可能早于本端完成ICE检查到达；暂存给PeerConnection，不能丢弃。 */
    memcpy(early_payload, buf, (size_t)payload_len);
    if (agent->nominated_pair->state == ICE_CANDIDATE_STATE_SUCCEEDED) {
      agent->selected_pair = agent->nominated_pair;
    }
    return payload_len;
  }

  if (agent->nominated_pair->state == ICE_CANDIDATE_STATE_SUCCEEDED) {
    agent->selected_pair = agent->nominated_pair;
    return 0;
  }

  return -1;
}

int agent_select_candidate_pair(Agent* agent) {
  int i;
  for (i = 0; i < agent->candidate_pairs_num; i++) {
    if (agent->candidate_pairs[i].state == ICE_CANDIDATE_STATE_FROZEN) {
      // nominate this pair
      agent->nominated_pair = &agent->candidate_pairs[i];
      agent->candidate_pairs[i].conncheck = 0;
      agent->candidate_pairs[i].state = ICE_CANDIDATE_STATE_INPROGRESS;
      return 0;
    } else if (agent->candidate_pairs[i].state == ICE_CANDIDATE_STATE_INPROGRESS) {
      agent->candidate_pairs[i].conncheck++;
      if (agent->candidate_pairs[i].conncheck < AGENT_CONNCHECK_MAX) {
        return 0;
      }
      agent->candidate_pairs[i].state = ICE_CANDIDATE_STATE_FAILED;
    } else if (agent->candidate_pairs[i].state == ICE_CANDIDATE_STATE_FAILED) {
    } else if (agent->candidate_pairs[i].state == ICE_CANDIDATE_STATE_SUCCEEDED) {
      // agent->selected_pair = &agent->candidate_pairs[i];
      return 0;
    }
  }
  // all candidate pairs are failed
  return -1;
}
