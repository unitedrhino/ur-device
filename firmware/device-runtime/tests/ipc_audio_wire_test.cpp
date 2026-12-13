// 文件说明：音频-only IPC 能力与邀请契约回归，确保不声明摄像头且只接受麦克风上行。
#include "ur/device/ipc_wire.hpp"

#include <gtest/gtest.h>

#include <string>

namespace ur::device {
namespace {
// audio_body 生成真实信封，供严格解析器消费。
std::string audio_body(const Envelope& message) {
    std::string body;
    EXPECT_EQ(encode_envelope(message, body), DecodeResult::Ok);
    return body;
}
}  // namespace

// AudioOnlyCapability 不上报视频或摄像头，但保留 ipcLiveView 与 Opus 能力。
TEST(IPCAudioWire, CapabilityOmitsVideoAndCamera) {
    IPCCapability capability;
    capability.camera_id.clear();
    capability.microphone = true;
    capability.audio_only = true;
    capability.local_accept = true;
    Envelope report;
    ASSERT_EQ(ipc_capability_command("cap-audio", capability, report), WireResult::Ok);
    EXPECT_NE(report.payload.find("\"ipcLiveView\""), std::string::npos);
    EXPECT_NE(report.payload.find("\"audio\""), std::string::npos);
    EXPECT_EQ(report.payload.find("\"video\""), std::string::npos);
    EXPECT_EQ(report.payload.find("\"cameras\""), std::string::npos);
}

// AudioOnlyInvite 接受 sourceId=mic 的单音频轨，拒绝视频轨和旧 cameraId 混用。
TEST(IPCAudioWire, DecodesAudioOnlyInvite) {
    IPCCapability capability;
    capability.camera_id.clear();
    capability.microphone = true;
    capability.audio_only = true;
    Envelope invite;
    invite.method = "sessionInvite";
    invite.session = "audio-view";
    invite.token = "invite-audio";
    invite.event_sequence = 1;
    invite.payload =
        R"({"purpose":"ipcLiveView","sourceId":"mic","transport":"webrtc","expiresAt":1020000,"admission":"direct","tracks":[{"trackId":"audio-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"}]})";
    IPCInvite decoded;
    ASSERT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded),
              WireResult::Ok);
    EXPECT_EQ(decoded.source_id, "mic");
    EXPECT_TRUE(decoded.video_track.empty());
    EXPECT_EQ(decoded.audio_track, "audio-1");

    invite.payload =
        R"({"purpose":"ipcLiveView","sourceId":"mic","cameraId":"front","transport":"webrtc","expiresAt":1020000,"admission":"direct","tracks":[{"trackId":"audio-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"}]})";
    EXPECT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded),
              WireResult::Invalid);
}

// P2PCapabilityAndInvite 显式能力才接受p2p路由，旧邀请继续按中继解析。
TEST(IPCAudioWire, P2PCapabilityAndInvite) {
    IPCCapability capability;
    capability.camera_id.clear();
    capability.microphone = true;
    capability.audio_only = true;
    capability.local_accept = true;
    capability.p2p = true;
    Envelope report;
    ASSERT_EQ(ipc_capability_command("cap-p2p", capability, report), WireResult::Ok);
    EXPECT_NE(report.payload.find("\"p2p\""), std::string::npos);

    Envelope invite;
    invite.method = "sessionInvite";
    invite.session = "p2p-view";
    invite.token = "invite-p2p";
    invite.event_sequence = 1;
    invite.payload = R"({"purpose":"ipcLiveView","sourceId":"mic","transport":"webrtc","route":"p2p","iceServers":[{"urls":"stun:stun.example:3478"},{"urls":"turn:turn.example:3478","username":"1900000000:session","credential":"temporary"}],"expiresAt":1020000,"admission":"direct","tracks":[{"trackId":"audio-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"}]})";
    IPCInvite decoded;
    ASSERT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded), WireResult::Ok);
    EXPECT_EQ(decoded.route, "p2p");
    ASSERT_EQ(decoded.ice_servers.size(), 2U);
    EXPECT_EQ(decoded.ice_servers[0].urls, "stun:stun.example:3478");
    EXPECT_EQ(decoded.ice_servers[1].username, "1900000000:session");
    EXPECT_EQ(decoded.ice_servers[1].credential, "temporary");
    const auto valid = invite.payload;
    auto bad = valid;
    auto at = bad.find(R"(,"credential":"temporary")");
    ASSERT_NE(at, std::string::npos);
    bad.erase(at, std::string(R"(,"credential":"temporary")").size());
    invite.payload = bad;
    EXPECT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded), WireResult::Invalid);
    invite.payload = valid;
    capability.p2p = false;
    EXPECT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded), WireResult::Invalid);
}

// RouteSwitch 按原session的eventSeq严格解析两阶段通知并构造实际Stopped上行。
TEST(IPCAudioWire, RouteSwitchStagesAndStopFactAreStrictlyBound) {
    const auto notice = [](std::string body, std::string method = "mediaUpdated") {
        Envelope event;
        event.method = std::move(method);
        event.session = "same-session";
        event.request = false;
        event.event_sequence = 8;
        event.payload = std::move(body);
        return event;
    };
    IPCRouteSwitchNotice decoded;
    ASSERT_EQ(decode_ipc_route_switch(
                  WireRoute::Signaling,
                  notice(R"({"switchId":"switch-1","stage":"stop","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":1900000000000})"),
                  decoded), WireResult::Ok);
    EXPECT_EQ(decoded.switch_id, "switch-1");
    EXPECT_EQ(decoded.stage, "stop");
    EXPECT_EQ(decoded.session, "same-session");
    EXPECT_EQ(decoded.event_sequence, 8U);
    auto negotiate = notice(R"({"switchId":"switch-1","stage":"negotiate","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":1900000000000})");
    ASSERT_EQ(decode_ipc_route_switch(WireRoute::Signaling, negotiate, decoded), WireResult::Ok);
    for (const auto& invalid : {
             notice(R"({"switchId":"switch-1","stage":"stop","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":3,"expiresAt":1900000000000})"),
             notice(R"({"switchId":"switch-1","stage":"stop","previousRoute":"relay","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":1900000000000})"),
             notice(R"({"switchId":"switch-1","stage":"stop","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":1900000000000,"extra":true})"),
             notice(R"({"switchId":"switch-1","stage":"stop","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":0})"),
             notice(R"({"switchId":"switch-1","stage":"unknown","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":1900000000000})"),
             notice(R"({"switchId":"switch-1","stage":"stop","previousRoute":"p2p","route":"relay","previousMediaRevision":1,"mediaRevision":2,"expiresAt":1900000000000})", "sessionEstablished")}) {
        EXPECT_EQ(decode_ipc_route_switch(WireRoute::Signaling, invalid, decoded), WireResult::Invalid);
    }
    EXPECT_EQ(decode_ipc_route_switch(WireRoute::Message, negotiate, decoded), WireResult::WrongRoute);

    Envelope stop;
    ASSERT_EQ(ipc_route_stop_command("stop-token", "same-session", "switch-1", 1, stop), WireResult::Ok);
    EXPECT_EQ(stop.method, "mediaState");
    EXPECT_TRUE(stop.request);
    EXPECT_EQ(stop.session, "same-session");
    EXPECT_EQ(stop.payload,
              R"({"switchId":"switch-1","state":"stopped","route":"p2p","mediaRevision":1})");
    IPCRouteStopFact fact;
    ASSERT_EQ(decode_ipc_route_stop_fact(stop, fact), WireResult::Ok);
    EXPECT_EQ(fact.switch_id, "switch-1");
    EXPECT_EQ(fact.media_revision, 1U);
    auto invalid_fact = stop;
    invalid_fact.payload.replace(invalid_fact.payload.find("stopped"), 7, "connected");
    EXPECT_EQ(decode_ipc_route_stop_fact(invalid_fact, fact), WireResult::Invalid);
    EXPECT_EQ(ipc_route_stop_command("stop-token", "same-session", "switch-1", 0, stop), WireResult::Invalid);
    Envelope failed;
    ASSERT_EQ(ipc_media_failed_command("failed-token", "same-session", 1,
                                       "transportFailed", failed), WireResult::Ok);
    EXPECT_EQ(failed.method, "mediaState");
    EXPECT_EQ(failed.payload,
              R"({"state":"failed","route":"p2p","mediaRevision":1,"reason":"transportFailed"})");
    EXPECT_EQ(ipc_media_failed_command("failed-token", "same-session", 1,
                                       "bad\nreason", failed), WireResult::Invalid);
}

// VideoCapabilityStillRequiresCamera 旧视频能力不因音频扩展而放松。
TEST(IPCAudioWire, VideoCapabilityStillRequiresCamera) {
    IPCCapability capability;
    capability.camera_id.clear();
    Envelope report;
    EXPECT_EQ(ipc_capability_command("cap-invalid", capability, report), WireResult::Invalid);
}
}  // namespace ur::device
