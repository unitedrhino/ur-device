#ifndef AGENT_H_
#define AGENT_H_

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base64.h"
#include "ice.h"
#include "socket.h"
#include "stun.h"
#include "utils.h"

#ifndef AGENT_MAX_DESCRIPTION
#define AGENT_MAX_DESCRIPTION 40960
#endif

#ifndef AGENT_MAX_CANDIDATES
#define AGENT_MAX_CANDIDATES 10
#endif

#ifndef AGENT_MAX_CANDIDATE_PAIRS
#define AGENT_MAX_CANDIDATE_PAIRS 100
#endif

typedef enum AgentMode {

  AGENT_MODE_CONTROLLED = 0,
  AGENT_MODE_CONTROLLING

} AgentMode;

#define AGENT_TURN_CHANNEL 0x4000
#define AGENT_TURN_USERNAME_MAX 128
#define AGENT_TURN_CREDENTIAL_MAX 512
#define AGENT_TURN_REALM_MAX 64
#define AGENT_TURN_NONCE_MAX 96

/* TurnState 保存单个TURN分配的中继候选、短期凭据及当前通道绑定；
 * 凭据只在内存使用，日志不输出用户名、密码或nonce。 */
typedef struct TurnState {
  int enabled;
  int allocated;
  int relay_only;
  int channel_ready;
  Address server_addr;
  Address relay_addr;
  Address channel_peer;
  char username[AGENT_TURN_USERNAME_MAX];
  char credential[AGENT_TURN_CREDENTIAL_MAX];
  char realm[AGENT_TURN_REALM_MAX];
  char nonce[AGENT_TURN_NONCE_MAX];
  uint32_t lifetime;
  uint32_t allocated_at;
  uint8_t* io_buf;
} TurnState;

typedef struct Agent Agent;

struct Agent {
  char remote_ufrag[ICE_UFRAG_LENGTH + 1];
  char remote_upwd[ICE_UPWD_LENGTH + 1];

  char local_ufrag[ICE_UFRAG_LENGTH + 1];
  char local_upwd[ICE_UPWD_LENGTH + 1];

  IceCandidate local_candidates[AGENT_MAX_CANDIDATES];
  IceCandidate remote_candidates[AGENT_MAX_CANDIDATES];

  int local_candidates_count;
  int remote_candidates_count;

  UdpSocket udp_sockets[2];

  Address host_addr;
  int b_host_addr;
  uint32_t binding_request_sent_time;
  /* 当前待响应STUN事务首次发送时间，用于有界超时；重试只刷新 sent_time。 */
  uint32_t binding_request_started_time;
  uint8_t binding_request_transaction_id[12];
  int binding_request_pending;

  /* 首次收到对端 binding request 的标志与时间（ms，ports_get_epoch_time）。
   * 平台在收到我方 USE-CANDIDATE 后会发起触发检查，该请求到达说明平台已
   * 进入候选对确认流程，DTLS 传输即将/已经就绪；peer_connection 用它决定
   * 何时启动 DTLS 握手，避免首包被尚未就绪的平台丢弃。 */
  int remote_binding_seen;
  uint32_t remote_binding_at;

  AgentMode mode;

  IceCandidatePair candidate_pairs[AGENT_MAX_CANDIDATE_PAIRS];
  IceCandidatePair* selected_pair;
  IceCandidatePair* nominated_pair;

  int candidate_pairs_num;
  int use_candidate;
  uint32_t transaction_id[3];
  TurnState turn;
};

void agent_gather_candidate(Agent* agent, const char* urls, const char* username, const char* credential);

/* agent_set_relay_only 仅收集TURN中继候选，不生成host候选（供强制TURN路径验证）。 */
void agent_set_relay_only(Agent* agent, int enabled);

void agent_create_ice_credential(Agent* agent);

void agent_get_local_description(Agent* agent, char* description, int length);

int agent_send(Agent* agent, const uint8_t* buf, int len);

int agent_recv(Agent* agent, uint8_t* buf, int len);

void agent_set_remote_description(Agent* agent, char* description);

int agent_select_candidate_pair(Agent* agent);

int agent_connectivity_check(Agent* agent, uint8_t* early_payload, int early_payload_cap);

int agent_send_binding_request(Agent* agent);

void agent_clear_candidates(Agent* agent);

int agent_create(Agent* agent);

void agent_destroy(Agent* agent);

void agent_update_candidate_pairs(Agent* agent);

#endif  // AGENT_H_
