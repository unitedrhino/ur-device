// 文件说明：覆盖humanCall P2P角色门控、真实ICE配置接收及Offer/Answer信令转发。
#include "ur/device/call_p2p_sdp.hpp"
#include "ur/device/human_call.hpp"

#include <gtest/gtest.h>

#include <deque>

#include "ur/device/envelope.hpp"

namespace ur::device {
namespace {

// P2PMqtt 只记录已编码信封，测试显式注入平台事件和响应顺序。
struct P2PMqtt final : MqttPort {
  std::deque<MqttEvent> events;
  std::vector<Envelope> sent;
  bool connect(const MqttConfig &) override { return true; }
  int subscribe(std::string_view) override { return 4; }
  bool publish(std::string_view, std::string_view body) override {
    Envelope envelope;
    if (decode_envelope(body, envelope) != DecodeResult::Ok)
      return false;
    sent.push_back(std::move(envelope));
    return true;
  }
  bool poll() override { return true; }
  std::optional<MqttEvent> take_event() override {
    if (events.empty())
      return std::nullopt;
    auto event = std::move(events.front());
    events.pop_front();
    return event;
  }
  void disconnect() override { events.clear(); }
  void down(const Envelope &message) {
    std::string body;
    EXPECT_EQ(encode_envelope(message, body), DecodeResult::Ok);
    events.push_back({MqttEvent::Kind::Message, 0, 0,
                      "$thing/down/signaling/p/d", std::move(body)});
  }
};

// P2PMedia 记录共享端口调用事实，SDP只借用稳定静态夹具，不伪装实际Peer连接。
struct P2PMedia final : CallMediaPort {
  bool is_available = true;
  bool p2p_configured = false;
  bool begun = false;
  bool is_connected = false;
  CallP2PRole role = CallP2PRole::Answerer;
  CallP2PMode mode = CallP2PMode::Video;
  CallP2PStartAuthorization authorization =
      CallP2PStartAuthorization::NotAuthorized;
  std::string ice_url;
  std::string turn_url;
  std::string turn_username;
  std::string turn_credential;
  std::string remote_offer;
  std::string remote_answer;
  unsigned legacy_begins = 0;
  unsigned p2p_begins = 0;
  unsigned answers = 0;
  unsigned closes = 0;
  static constexpr std::string_view kLocalSdp = "v=0\r\ns=local-answer\r\n";

  bool available() const override { return is_available; }
  bool prepare() override { return true; }
  bool voice_supported() const override { return true; }
  bool prepare_voice(const CallVoiceProfile &) override { return true; }
  bool begin() override {
    ++legacy_begins;
    return true;
  }
  bool configure_p2p_ice(std::string_view url) override {
    if (!url.empty() && !call_sdp::ValidateP2PIceServerUrl(url))
      return false;
    ice_url.assign(url);
    p2p_configured = true;
    return true;
  }
  bool configure_p2p_turn_ice(std::string_view url, std::string_view username,
                              std::string_view credential) override {
    if (url.substr(0, 5) != "turn:" || username.empty() || credential.empty() ||
        !call_sdp::ValidateP2PIceServerUrl(url))
      return false;
    turn_url.assign(url);
    turn_username.assign(username);
    turn_credential.assign(credential);
    p2p_configured = true;
    return true;
  }
  bool begin_p2p(CallP2PMode selected_mode, CallP2PRole selected_role,
                 CallP2PStartAuthorization selected_authorization,
                 std::string_view offer) override {
    if (!p2p_configured ||
        selected_authorization != CallP2PStartAuthorization::AfterAccept ||
        (selected_role == CallP2PRole::Offerer && !offer.empty()) ||
        (selected_role == CallP2PRole::Answerer &&
         !call_sdp::ValidateP2PRemoteOffer(offer,
                                           selected_mode == CallP2PMode::Voice
                                               ? call_sdp::MediaMode::Voice
                                               : call_sdp::MediaMode::Video)))
      return false;
    ++p2p_begins;
    mode = selected_mode;
    role = selected_role;
    authorization = selected_authorization;
    remote_offer.assign(offer);
    begun = true;
    return true;
  }
  std::optional<std::string_view> take_p2p_local_description() override {
    if (!begun)
      return std::nullopt;
    return kLocalSdp;
  }
  bool p2p_remote_offer_matches(std::string_view offer) const override {
    return offer == remote_offer;
  }
  bool p2p_remote_answer_matches(std::string_view answer) const override {
    return answer == remote_answer;
  }
  CallP2PState p2p_state() const override {
    return is_connected ? CallP2PState::Connected
           : begun      ? CallP2PState::Checking
                        : CallP2PState::New;
  }
  bool configure_udp_av(bool enabled) override { return !enabled; }
  bool configure_video_receive(bool) override { return true; }
  bool apply_answer(std::string_view answer) override {
    const bool valid = p2p_configured
                           ? call_sdp::ValidateP2PRemoteAnswer(
                                 answer, mode == CallP2PMode::Voice
                                             ? call_sdp::MediaMode::Voice
                                             : call_sdp::MediaMode::Video)
                           : answer.substr(0, 5) == "v=0\r\n";
    if (valid) {
      ++answers;
      remote_answer.assign(answer);
    }
    return valid;
  }
  bool connected() const override { return is_connected; }
  void close() override {
    ++closes;
    begun = is_connected = p2p_configured = false;
    ice_url.clear();
    turn_url.clear();
    turn_username.clear();
    turn_credential.clear();
    remote_offer.clear();
    remote_answer.clear();
  }
};

// Ready 把真实client推进到已确认能力状态，不跳过SUBACK或能力ACK。
void Ready(HumanCallClient &client, P2PMqtt &mqtt, bool borrowed = false) {
  if (borrowed) {
    ASSERT_TRUE(client.start_shared(1));
    return;
  }
  ASSERT_TRUE(client.start(MqttConfig{}, 1));
  mqtt.events.push_back({MqttEvent::Kind::Connected, 0, 0, {}, {}});
  client.poll(2, 1000);
  mqtt.events.push_back({MqttEvent::Kind::Subscribed, 4, 0, {}, {}});
  client.poll(3, 1000);
  ASSERT_EQ(mqtt.sent.back().method, "capabilityReport");
  Envelope accepted;
  accepted.request = false;
  accepted.token = mqtt.sent.back().token;
  accepted.method = "requestAck";
  accepted.code = 200;
  accepted.payload =
      R"({"requestMethod":"capabilityReport","result":{"acceptedRevision":1}})";
  mqtt.down(accepted);
  client.poll(4, 1000);
  ASSERT_EQ(client.state(), HumanCallState::Available);
}

// Deliver 同线程调用共享连接分派入口，模拟宿主验证Topic后交付的信令事件。
bool Deliver(HumanCallClient &client, const Envelope &message,
             std::uint64_t now) {
  std::string body;
  if (encode_envelope(message, body) != DecodeResult::Ok)
    return false;
  return client.receive_shared("$thing/down/signaling/p/d", body, now, 1000000);
}

// Reply constructs a response correlated with an exact request token and
// session.
Envelope Reply(const Envelope &request, std::string method,
               std::string payload) {
  Envelope response;
  response.request = false;
  response.token = request.token;
  response.method = std::move(method);
  response.session = request.session;
  response.code = 200;
  response.payload = std::move(payload);
  return response;
}

// OfferSdp matches the narrow P2P offer contract accepted by the device
// answerer.
const std::string kOfferSdp =
    "v=0\r\n"
    "o=- 1 1 IN IP4 0.0.0.0\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=group:BUNDLE 1 2\r\n"
    "a=ice-ufrag:abcd\r\n"
    "a=ice-pwd:abcdefghijklmnopqrstuvwxyz123456\r\n"
    "a=fingerprint:sha-256 00:11:22:33:44:55\r\n"
    "a=setup:actpass\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 "
    "profile-level-id=42e01f;level-asymmetry-allowed=1;packetization-mode=1\r\n"
    "a=ssrc:101 cname:video\r\n"
    "a=sendrecv\r\n"
    "a=mid:1\r\n"
    "a=rtcp-mux\r\n"
    "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=rtpmap:111 opus/48000/2\r\n"
    "a=ssrc:202 cname:audio\r\n"
    "a=sendrecv\r\n"
    "a=mid:2\r\n"
    "a=rtcp-mux\r\n"
    "a=candidate:1 1 UDP 2130706431 192.0.2.10 5000 typ host\r\n";

std::string EscapeJson(std::string_view value) {
  std::string escaped;
  for (const char ch : value) {
    if (ch == 92 || ch == 34)
      escaped.push_back(92);
    if (ch == 13) {
      escaped.push_back(92);
      escaped.push_back('r');
    } else if (ch == 10) {
      escaped.push_back(92);
      escaped.push_back('n');
    } else {
      escaped.push_back(ch);
    }
  }
  return escaped;
}

std::string P2PInvitePayload(std::string_view stun_url) {
  const std::string ice_mode = stun_url.empty() ? "hostOnly" : "stunOnly";
  const std::string ice =
      stun_url.empty()
          ? R"([])"
          : std::string(R"([{"urls":")") + std::string(stun_url) + R"("}])";
  return std::string(
             R"({"purpose":"humanCall","callType":"video","admission":"accept","transport":"webrtc","route":"p2p","iceMode":")") +
         ice_mode + R"(","iceServers":)" + ice +
         R"(,"role":"offerer","mediaRevision":1,"relayStatus":"unavailable","expiresAt":9000000,"callGroupId":"group","tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})";
}

std::string P2PTurnInvitePayload(std::string_view servers_json) {
  return std::string(
             R"json({"purpose":"humanCall","callType":"video","admission":"accept","transport":"webrtc","route":"p2p","iceMode":"turnOnly","iceServers":)json") +
         std::string(servers_json) +
         R"json(,"role":"offerer","mediaRevision":1,"relayStatus":"unavailable","expiresAt":9000000,"callGroupId":"group","tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})json";
}

std::string P2PVoiceInvitePayload() {
  return R"({"purpose":"humanCall","callType":"voice","admission":"accept","transport":"webrtc","route":"p2p","iceMode":"hostOnly","iceServers":[],"role":"offerer","mediaRevision":1,"relayStatus":"unavailable","expiresAt":9000000,"callGroupId":"voice-group","tracks":[{"trackId":"voice","kind":"audio","sourceId":"microphone","sourceType":"microphone","direction":"sendrecv","codec":"opus","state":"requested"}]})";
}

std::string P2PVideoAnswerSdp() {
  std::string answer = kOfferSdp;
  answer.replace(answer.find("a=setup:actpass"), 15, "a=setup:active");
  return answer;
}

std::string P2PVideoAnswerPayload() {
  return std::string(
             R"({"mediaRevision":1,"route":"p2p","webrtc":{"iceMode":"complete","sdp":")") +
         EscapeJson(P2PVideoAnswerSdp()) + R"("}})";
}

TEST(HumanCallP2P, CapabilityUsesPlatformHumanCallShapeAndHonestCallTypes) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.mode = HumanCallMode::Voice;
  config.p2p = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-capability", config);
  Ready(client, mqtt);
  ASSERT_EQ(mqtt.sent.front().method, "capabilityReport");
  const auto &payload = mqtt.sent.front().payload;
  EXPECT_NE(
      payload.find(
          R"("humanCall":{"callTypes":["voice"],"ice":true,"iceModes":["hostOnly","stunOnly","turnOnly"],"relayFallback":true,"roles":["offerer","answerer"],"routes":["auto","p2p","relay"],"transport":"webrtc"})"),
      std::string::npos)
      << payload;
  EXPECT_EQ(payload.find(R"("callTypes":["voice","video"])"),
            std::string::npos);
  EXPECT_NE(payload.find(R"("features":["audio","localAccept"])"),
            std::string::npos);
  EXPECT_EQ(payload.find(R"("cameras")"), std::string::npos);
}

TEST(HumanCallP2P, MixedVoiceAndVideoCapabilityDeclaresBothTypes) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.mode = HumanCallMode::Voice;
  config.voice_and_video = true;
  config.p2p = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-mixed-capability", config);
  ASSERT_TRUE(client.start(MqttConfig{}, 1));
  mqtt.events.push_back({MqttEvent::Kind::Connected, 0, 0, {}, {}});
  client.poll(2, 1000);
  mqtt.events.push_back({MqttEvent::Kind::Subscribed, 4, 0, {}, {}});
  client.poll(3, 1000);
  const auto &payload = mqtt.sent.back().payload;
  EXPECT_NE(payload.find(R"("callTypes":["voice","video"])"),
            std::string::npos);
  EXPECT_NE(payload.find(R"("features":["audio","video","localAccept"])"),
            std::string::npos);
}

TEST(HumanCallP2P, OfferStartsOnlyAfterLocalAcceptAckAndUsesPlatformIce) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-offerer", config);
  Ready(client, mqtt, true);

  Envelope invite;
  invite.request = true;
  invite.token = "remote-invite";
  invite.method = "sessionInvite";
  invite.session = "call-session";
  invite.event_sequence = 1;
  invite.payload = P2PInvitePayload("stun:stun.example.com:3478");
  ASSERT_TRUE(Deliver(client, invite, 5));
  ASSERT_EQ(client.state(), HumanCallState::Ringing);
  EXPECT_EQ(media.p2p_begins, 0);

  ASSERT_TRUE(client.accept(6));
  EXPECT_EQ(mqtt.sent.back().method, "sessionAccept");
  EXPECT_EQ(media.p2p_begins, 0);
  const auto accepted = Reply(
      mqtt.sent.back(), "requestAck",
      R"({"requestMethod":"sessionAccept","result":{"state":"negotiating"}})");
  ASSERT_TRUE(Deliver(client, accepted, 7));
  EXPECT_EQ(client.state(), HumanCallState::Negotiating);
  EXPECT_EQ(media.p2p_begins, 1);
  EXPECT_EQ(media.role, CallP2PRole::Offerer);
  EXPECT_EQ(media.authorization, CallP2PStartAuthorization::AfterAccept);
  EXPECT_EQ(media.ice_url, "stun:stun.example.com:3478");
  EXPECT_TRUE(client.p2p_offer_pending());
  ASSERT_TRUE(client.offer_ready(P2PMedia::kLocalSdp, 8));
  const auto offer = mqtt.sent.back();
  EXPECT_EQ(offer.method, "mediaOffer");
  EXPECT_NE(offer.payload.find(R"("route":"p2p")"), std::string::npos);
  EXPECT_EQ(offer.payload.find(R"("role")"), std::string::npos);
  const auto waiting = Reply(
      offer, "requestAck",
      R"({"requestMethod":"mediaOffer","result":{"state":"forwarded","mediaRevision":1}})");
  ASSERT_TRUE(Deliver(client, waiting, 9));
  EXPECT_EQ(client.state(), HumanCallState::Negotiating);
  const auto answer = Reply(offer, "mediaAnswer", P2PVideoAnswerPayload());
  ASSERT_TRUE(Deliver(client, answer, 10));
  EXPECT_EQ(media.answers, 1);
  EXPECT_EQ(client.state(), HumanCallState::ConnectingMedia);
  ASSERT_TRUE(Deliver(client, waiting, 11));
  ASSERT_TRUE(Deliver(client, answer, 12));
  EXPECT_EQ(media.answers, 1);
  media.is_connected = true;
  ASSERT_TRUE(client.media_connected(13));
  EXPECT_EQ(client.state(), HumanCallState::WaitingEstablished);
  EXPECT_EQ(mqtt.sent.back().method, "mediaState");
  EXPECT_NE(mqtt.sent.back().payload.find(R"("route":"p2p")"),
            std::string::npos)
      << mqtt.sent.back().payload;
}

TEST(HumanCallP2P, TurnOnlyInvitePassesScopedCredentialsAndRejectsMalformedServers) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-turn-only", config);
  Ready(client, mqtt, true);

  Envelope invite;
  invite.request = true;
  invite.token = "turn-invite";
  invite.method = "sessionInvite";
  invite.session = "turn-session";
  invite.event_sequence = 1;
  invite.payload = P2PTurnInvitePayload(
      R"([{"urls":"turn:relay.example.com:3478","username":"1900000000:turn-session","credential":"short-lived-credential"}])");
  ASSERT_TRUE(Deliver(client, invite, 5));
  ASSERT_EQ(client.state(), HumanCallState::Ringing);
  ASSERT_TRUE(client.accept(6));
  const auto accepted = Reply(
      mqtt.sent.back(), "requestAck",
      R"({"requestMethod":"sessionAccept","result":{"state":"negotiating"}})");
  ASSERT_TRUE(Deliver(client, accepted, 7));
  EXPECT_EQ(media.p2p_begins, 1);
  EXPECT_EQ(media.turn_url, "turn:relay.example.com:3478");
  EXPECT_EQ(media.turn_username, "1900000000:turn-session");
  EXPECT_EQ(media.turn_credential, "short-lived-credential");
  EXPECT_TRUE(media.ice_url.empty());

  for (const auto* servers : {
           R"([])",
           R"([{"urls":"turn:relay.example.com:3478","username":"1900000000:turn-session"}])",
           R"([{"urls":"turn:relay.example.com:3478","username":"1900000000:turn-session","credential":"ok","extra":1}])",
           R"([{"urls":"turns:relay.example.com:5349","username":"u","credential":"c"}])",
           R"([{"urls":"turn:relay.example.com:3478?transport=udp","username":"u","credential":"c"}])",
           R"([{"urls":"turn:[2001:db8::1]:3478","username":"u","credential":"c"}])",
           R"([{"urls":"turn:relay.example.com:3478","username":"bad\nuser","credential":"c"}])",
           R"([{"urls":"turn:relay.example.com:3478","username":"u","credential":"c"},{"urls":"turn:relay2.example.com:3478","username":"u","credential":"c"}])",
       }) {
    P2PMqtt bad_mqtt;
    P2PMedia bad_media;
    HumanCallClient bad_client(bad_mqtt, bad_media, "p/d", "p2p-turn-invalid", config);
    Ready(bad_client, bad_mqtt, true);
    Envelope bad = invite;
    bad.payload = P2PTurnInvitePayload(servers);
    EXPECT_FALSE(Deliver(bad_client, bad, 5)) << servers;
    EXPECT_EQ(bad_media.p2p_begins, 0U);
  }
}

TEST(HumanCallP2P, VoiceUsesSingleOpusTrackAndExplicitVoiceMode) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.mode = HumanCallMode::Voice;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-voice", config);
  Ready(client, mqtt, true);

  Envelope invite;
  invite.request = true;
  invite.token = "voice-invite";
  invite.method = "sessionInvite";
  invite.session = "voice-session";
  invite.event_sequence = 1;
  invite.payload = P2PVoiceInvitePayload();
  ASSERT_TRUE(Deliver(client, invite, 5));
  ASSERT_TRUE(client.accept(6));
  const auto accepted = Reply(
      mqtt.sent.back(), "requestAck",
      R"({"requestMethod":"sessionAccept","result":{"state":"negotiating"}})");
  ASSERT_TRUE(Deliver(client, accepted, 7));
  EXPECT_EQ(media.p2p_begins, 1);
  EXPECT_EQ(media.mode, CallP2PMode::Voice);
  EXPECT_EQ(media.role, CallP2PRole::Offerer);
  EXPECT_TRUE(client.p2p_offer_pending());
}

TEST(HumanCallP2P, CallerWaitsForForwardedAcceptedOfferThenAnswersOnce) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-answerer", config);
  Ready(client, mqtt, true);
  ASSERT_TRUE(client.dial("product:peer", 5));
  const auto create = mqtt.sent.back();
  EXPECT_NE(create.payload.find(R"("route":"auto")"), std::string::npos);
  EXPECT_NE(create.payload.find(R"("fallbackRequired":true)"),
            std::string::npos);
  EXPECT_EQ(create.payload.find(R"("role")"), std::string::npos);
  Envelope created = Reply(
      create, "sessionCreated",
      R"({"state":"inviting","callGroupId":"group","selected":{"transport":"webrtc","route":"p2p","iceMode":"hostOnly","iceServers":[],"role":"answerer","mediaRevision":1,"relayStatus":"unavailable"},"tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})");
  created.session = "call-session";
  ASSERT_TRUE(Deliver(client, created, 6));
  ASSERT_EQ(client.state(), HumanCallState::Negotiating);
  EXPECT_EQ(media.legacy_begins, 0);
  EXPECT_EQ(media.p2p_begins, 0);
  EXPECT_FALSE(client.p2p_offer_pending());

  Envelope remote_offer;
  remote_offer.request = true;
  remote_offer.token = "callee-offer";
  remote_offer.method = "mediaOffer";
  remote_offer.session = "call-session";
  remote_offer.payload =
      std::string(
          R"({"mediaRevision":1,"route":"p2p","webrtc":{"iceMode":"complete","sdp":")") +
      EscapeJson(kOfferSdp) + R"("}})";
  std::string body;
  ASSERT_EQ(encode_envelope(remote_offer, body), DecodeResult::Ok);
  ASSERT_TRUE(
      client.receive_shared("$thing/down/signaling/p/d", body, 7, 1000000));
  EXPECT_EQ(media.p2p_begins, 1);
  EXPECT_EQ(media.role, CallP2PRole::Answerer);
  EXPECT_EQ(media.remote_offer, kOfferSdp);
  ASSERT_EQ(mqtt.sent.back().method, "mediaAnswer");
  EXPECT_EQ(mqtt.sent.back().token, "callee-offer");
  EXPECT_TRUE(mqtt.sent.back().request);
  EXPECT_FALSE(mqtt.sent.back().code.has_value());
  EXPECT_NE(mqtt.sent.back().payload.find(R"("route":"p2p")"),
            std::string::npos);
  EXPECT_EQ(mqtt.sent.back().payload.find(R"("role")"), std::string::npos);

  ASSERT_TRUE(
      client.receive_shared("$thing/down/signaling/p/d", body, 8, 1000000));
  EXPECT_EQ(media.p2p_begins, 1);
  EXPECT_EQ(mqtt.sent.back().method, "mediaAnswer");
  media.is_connected = true;
  EXPECT_EQ(client.state(), HumanCallState::Negotiating);
  EXPECT_FALSE(client.media_connected(9));
  EXPECT_EQ(mqtt.sent.back().method, "mediaAnswer");
  Envelope forwarded_answer = Reply(
      mqtt.sent.back(), "requestAck",
      R"({"requestMethod":"mediaAnswer","result":{"mediaRevision":1,"state":"forwarded"}})");
  ASSERT_TRUE(Deliver(client, forwarded_answer, 10));
  EXPECT_EQ(client.state(), HumanCallState::ConnectingMedia);
  ASSERT_TRUE(client.media_connected(11));
  EXPECT_EQ(mqtt.sent.back().method, "mediaState");
  auto changed = remote_offer;
  changed.payload.replace(changed.payload.find("192.0.2.10"), 10, "192.0.2.11");
  std::string changed_body;
  ASSERT_EQ(encode_envelope(changed, changed_body), DecodeResult::Ok);
  EXPECT_FALSE(client.receive_shared("$thing/down/signaling/p/d", changed_body,
                                     12, 1000000));
}

TEST(HumanCallP2P, RejectedForwardedOfferFailsTheLegWithoutWaitingOrRetrying) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-rejected-offer", config);
  Ready(client, mqtt, true);
  Envelope invite;
  invite.request = true;
  invite.token = "remote-invite";
  invite.method = "sessionInvite";
  invite.session = "rejected-session";
  invite.event_sequence = 1;
  invite.payload = P2PInvitePayload("");
  ASSERT_TRUE(Deliver(client, invite, 5));
  ASSERT_TRUE(client.accept(6));
  ASSERT_TRUE(Deliver(
      client,
      Reply(
          mqtt.sent.back(), "requestAck",
          R"({"requestMethod":"sessionAccept","result":{"state":"negotiating"}})"),
      7));
  ASSERT_TRUE(client.offer_ready(P2PMedia::kLocalSdp, 8));
  const auto offer = mqtt.sent.back();
  Envelope rejected;
  rejected.request = false;
  rejected.token = offer.token;
  rejected.method = "mediaAnswer";
  rejected.session = offer.session;
  rejected.code = 403;
  rejected.payload =
      R"({"requestMethod":"mediaOffer","reason":"callNotAccepted"})";
  EXPECT_FALSE(Deliver(client, rejected, 9));
  EXPECT_EQ(client.state(), HumanCallState::Failed);
  EXPECT_GT(media.closes, 0U);
}

TEST(HumanCallP2P, UnsupportedOrMismatchedRouteFailsBeforePeerBegin) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-invalid", config);
  Ready(client, mqtt, true);
  ASSERT_TRUE(client.dial("product:peer", 5));
  const auto create = mqtt.sent.back();
  EXPECT_NE(create.payload.find(R"("route":"auto")"), std::string::npos);
  EXPECT_NE(create.payload.find(R"("fallbackRequired":true)"),
            std::string::npos);
  EXPECT_EQ(create.payload.find(R"("role")"), std::string::npos);
  auto created = Reply(
      create, "sessionCreated",
      R"({"state":"inviting","callGroupId":"group","selected":{"transport":"webrtc","route":"p2p","iceMode":"stunOnly","iceServers":[{"urls":"turn:relay.example.com:3478"}],"role":"answerer","mediaRevision":1,"relayStatus":"unavailable"},"tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})");
  mqtt.down(created);
  EXPECT_FALSE(client.receive_shared(
      "$thing/down/signaling/p/d",
      [&] {
        std::string body;
        EXPECT_EQ(encode_envelope(created, body), DecodeResult::Ok);
        return body;
      }(),
      6, 1000000));
  EXPECT_EQ(media.p2p_begins, 0);
  EXPECT_EQ(media.legacy_begins, 0);
}

TEST(HumanCallP2P, ExplicitRelaySelectionUsesLegacyRelayWithoutP2P) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-relay-selected", config);
  Ready(client, mqtt, true);
  ASSERT_TRUE(client.dial("product:peer", 5));
  const auto create = mqtt.sent.back();
  EXPECT_NE(create.payload.find(R"("route":"auto")"), std::string::npos);
  EXPECT_NE(create.payload.find(R"("fallbackRequired":true)"),
            std::string::npos);
  auto created = Reply(
      create, "sessionCreated",
      R"({"state":"inviting","callGroupId":"group","selected":{"transport":"webrtc","route":"relay","role":"answerer","mediaRevision":1,"relayStatus":"reserved"},"tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})");
  created.session = "relay-session";
  ASSERT_TRUE(Deliver(client, created, 6));
  EXPECT_EQ(client.state(), HumanCallState::Negotiating);
  EXPECT_EQ(media.legacy_begins, 1);
  EXPECT_EQ(media.p2p_begins, 0);
  EXPECT_FALSE(client.p2p_active());
  EXPECT_EQ(client.media_revision(), 1);
  ASSERT_TRUE(client.offer_ready("v=0\r\ns=relay-offer\r\n", 7));
  const auto offer = mqtt.sent.back();
  EXPECT_NE(offer.payload.find(R"("mediaRevision":1)"), std::string::npos);
  EXPECT_EQ(offer.payload.find(R"("route")"), std::string::npos);
}

TEST(HumanCallP2P, FailureSwitchesToReservedRelayWithIncrementedRevision) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-fallback-switch", config);
  Ready(client, mqtt, true);
  ASSERT_TRUE(client.dial("product:peer", 5));
  const auto create = mqtt.sent.back();
  auto created = Reply(
      create, "sessionCreated",
      R"({"state":"inviting","callGroupId":"group","selected":{"transport":"webrtc","route":"p2p","iceMode":"hostOnly","iceServers":[],"role":"answerer","mediaRevision":1,"relayStatus":"reserved","fallbackRequired":true},"tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})");
  created.session = "switch-session";
  ASSERT_TRUE(Deliver(client, created, 6));
  EXPECT_TRUE(client.p2p_active());
  EXPECT_TRUE(client.p2p_fallback_enabled());
  Envelope remote_offer;
  remote_offer.request = true;
  remote_offer.token = "remote-offer";
  remote_offer.method = "mediaOffer";
  remote_offer.session = "switch-session";
  remote_offer.payload =
      std::string(
          R"({"mediaRevision":1,"route":"p2p","webrtc":{"iceMode":"complete","sdp":")") +
      EscapeJson(kOfferSdp) + R"("}})";
  ASSERT_TRUE(Deliver(client, remote_offer, 7));
  ASSERT_EQ(mqtt.sent.back().method, "mediaAnswer");
  const auto answer_request = mqtt.sent.back();
  ASSERT_TRUE(Deliver(
      client,
      Reply(answer_request, "requestAck",
            R"({"requestMethod":"mediaAnswer","result":{"mediaRevision":1,"state":"forwarded"}})"),
      8));
  EXPECT_EQ(client.state(), HumanCallState::ConnectingMedia);
  media.is_connected = true;
  ASSERT_GE(client.negotiation_round(), 1U);
  const auto round_before = client.negotiation_round();
  ASSERT_TRUE(client.media_connected(10));
  const auto state_request = mqtt.sent.back();
  EXPECT_NE(state_request.payload.find(R"("route":"p2p")"), std::string::npos);
  ASSERT_TRUE(Deliver(
      client,
      Reply(state_request, "requestAck",
            R"({"requestMethod":"mediaState","result":{"mediaRevision":1,"state":"connected"}})"),
      11));
  Envelope established;
  established.request = false;
  established.token = "established-1";
  established.method = "sessionEstablished";
  established.session = "switch-session";
  established.event_sequence = 1;
  established.payload = R"({"state":"established","mediaRevision":1})";
  ASSERT_TRUE(Deliver(client, established, 12));
  ASSERT_EQ(client.state(), HumanCallState::Connected);

  media.is_connected = false;
  ASSERT_TRUE(client.p2p_media_failed(20, "iceDisconnected"));
  const auto failed = mqtt.sent.back();
  EXPECT_EQ(failed.method, "mediaState");
  EXPECT_NE(failed.payload.find(R"("mediaRevision":1)"), std::string::npos);
  EXPECT_NE(failed.payload.find(R"("route":"p2p")"), std::string::npos);
  EXPECT_NE(failed.payload.find(R"("state":"failed")"), std::string::npos);
  ASSERT_TRUE(Deliver(
      client,
      Reply(failed, "requestAck",
            R"({"requestMethod":"mediaState","result":{"mediaRevision":1,"state":"switching"}})"),
      21));
  const auto closes_before = media.closes;

  Envelope stop_notice;
  stop_notice.request = false;
  stop_notice.token = "switch-stop-event";
  stop_notice.method = "mediaUpdated";
  stop_notice.session = "switch-session";
  stop_notice.event_sequence = 2;
  stop_notice.payload =
      R"({"switchId":"switch-1","stage":"stop","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":9000000})";
  ASSERT_TRUE(Deliver(client, stop_notice, 22));
  EXPECT_GT(media.closes, closes_before);
  const auto stop_fact = mqtt.sent.back();
  EXPECT_EQ(stop_fact.method, "mediaState");
  EXPECT_NE(stop_fact.payload.find(R"("switchId":"switch-1")"), std::string::npos);
  EXPECT_NE(stop_fact.payload.find(R"("state":"stopped")"), std::string::npos);
  EXPECT_NE(stop_fact.payload.find(R"("mediaRevision":1)"), std::string::npos);
  EXPECT_TRUE(client.p2p_switching());

  Envelope negotiate_notice = stop_notice;
  negotiate_notice.token = "switch-negotiate-event";
  negotiate_notice.event_sequence = 3;
  negotiate_notice.payload =
      R"({"switchId":"switch-1","stage":"negotiate","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":9000000})";
  ASSERT_TRUE(Deliver(client, negotiate_notice, 24));
  // 平台先投递协商通知再重投原停流ACK时，已取消旧请求的迟到应答不能使新中继腿失败。
  ASSERT_TRUE(Deliver(
      client,
      Reply(stop_fact, "requestAck",
            R"({"requestMethod":"mediaState","result":{"mediaRevision":1,"state":"stopped"}})"),
      24));
  EXPECT_EQ(client.state(), HumanCallState::Negotiating);
  EXPECT_FALSE(client.p2p_active());
  EXPECT_FALSE(client.p2p_switching());
  EXPECT_EQ(client.media_revision(), 2);
  EXPECT_EQ(media.legacy_begins, 1);
  EXPECT_GT(client.negotiation_round(), round_before);

  ASSERT_TRUE(client.offer_ready("v=0\r\ns=relay-offer\r\n", 25));
  const auto relay_offer = mqtt.sent.back();
  EXPECT_NE(relay_offer.payload.find(R"("mediaRevision":2)"), std::string::npos);
  EXPECT_EQ(relay_offer.payload.find(R"("route")"), std::string::npos);
  Envelope relay_answer =
      Reply(relay_offer, "mediaAnswer",
            R"({"mediaRevision":2,"webrtc":{"iceMode":"complete","sdp":"v=0\r\ns=relay-answer\r\n"}})");
  ASSERT_TRUE(Deliver(client, relay_answer, 26));
  EXPECT_EQ(client.state(), HumanCallState::ConnectingMedia);
  media.is_connected = true;
  ASSERT_TRUE(client.media_connected(27));
  const auto relay_state = mqtt.sent.back();
  EXPECT_NE(relay_state.payload.find(R"("mediaRevision":2)"), std::string::npos);
  EXPECT_EQ(relay_state.payload.find(R"("route")"), std::string::npos);
  ASSERT_TRUE(Deliver(
      client,
      Reply(relay_state, "requestAck",
            R"({"requestMethod":"mediaState","result":{"mediaRevision":2,"state":"connected"}})"),
      28));
  Envelope relay_established = established;
  relay_established.token = "established-2";
  relay_established.event_sequence = 4;
  relay_established.payload = R"({"state":"established","mediaRevision":2})";
  ASSERT_TRUE(Deliver(client, relay_established, 29));
  EXPECT_EQ(client.state(), HumanCallState::Connected);

  ASSERT_TRUE(client.control_track("mic-1", true, 30));
  const auto track = mqtt.sent.back();
  EXPECT_NE(track.payload.find(R"("mediaRevision":2)"), std::string::npos);
  Envelope track_state;
  track_state.request = false;
  track_state.token = track.token;
  track_state.method = "trackState";
  track_state.session = "switch-session";
  track_state.code = 200;
  track_state.payload =
      R"({"trackId":"mic-1","state":"paused","mediaRevision":2})";
  ASSERT_TRUE(Deliver(client, track_state, 31));
  EXPECT_FALSE(client.track_control_pending());
}

TEST(HumanCallP2P, AnswererInviteEnablesReservedFallback) {
  P2PMqtt mqtt;
  P2PMedia media;
  HumanCallConfig config;
  config.p2p = true;
  config.borrowed_connection = true;
  HumanCallClient client(mqtt, media, "p/d", "p2p-answerer-fallback", config);
  Ready(client, mqtt, true);
  Envelope invite;
  invite.request = true;
  invite.token = "fallback-invite";
  invite.method = "sessionInvite";
  invite.session = "fallback-invite-session";
  invite.event_sequence = 1;
  invite.payload =
      R"({"purpose":"humanCall","callType":"video","admission":"accept","transport":"webrtc","route":"p2p","iceMode":"hostOnly","iceServers":[],"role":"offerer","mediaRevision":1,"relayStatus":"reserved","fallbackRequired":true,"expiresAt":9000000,"callGroupId":"group","tracks":[{"trackId":"mic-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"},{"trackId":"speaker-1","kind":"audio","sourceId":"speaker","direction":"recvonly","codec":"opus","state":"requested"},{"trackId":"video-1","kind":"video","sourceId":"front","direction":"sendonly","codec":"H264","state":"requested"}]})";
  ASSERT_TRUE(Deliver(client, invite, 5));
  ASSERT_TRUE(client.accept(6));
  ASSERT_TRUE(Deliver(
      client,
      Reply(mqtt.sent.back(), "requestAck",
            R"({"requestMethod":"sessionAccept","result":{"state":"negotiating"}})"),
      7));
  EXPECT_TRUE(client.p2p_active());
  EXPECT_TRUE(client.p2p_fallback_enabled());
  EXPECT_TRUE(client.p2p_failure_reportable());
}

} // namespace
} // namespace ur::device
