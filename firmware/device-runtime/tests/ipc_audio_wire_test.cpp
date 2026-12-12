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
    invite.payload = R"({"purpose":"ipcLiveView","sourceId":"mic","transport":"webrtc","route":"p2p","expiresAt":1020000,"admission":"direct","tracks":[{"trackId":"audio-1","kind":"audio","sourceId":"mic","direction":"sendonly","codec":"opus","state":"requested"}]})";
    IPCInvite decoded;
    ASSERT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded), WireResult::Ok);
    EXPECT_EQ(decoded.route, "p2p");
    capability.p2p = false;
    EXPECT_EQ(decode_ipc_invite(WireRoute::Signaling, audio_body(invite), capability, decoded), WireResult::Invalid);
}

// VideoCapabilityStillRequiresCamera 旧视频能力不因音频扩展而放松。
TEST(IPCAudioWire, VideoCapabilityStillRequiresCamera) {
    IPCCapability capability;
    capability.camera_id.clear();
    Envelope report;
    EXPECT_EQ(ipc_capability_command("cap-invalid", capability, report), WireResult::Invalid);
}
}  // namespace ur::device
