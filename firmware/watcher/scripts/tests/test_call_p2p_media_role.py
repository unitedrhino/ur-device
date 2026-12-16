# 文件说明：验证真实libpeer SDP构造输出及Watcher P2P媒体角色、ICE与relay兼容边界。
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class CallP2PMediaRoleTest(unittest.TestCase):
    def test_executable_p2p_sdp_and_peer_api(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        self.assertIsNotNone(compiler, "C++ compiler required for executable P2P test")
        source = r'''#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include "ur/device/call_p2p_sdp.hpp"
#include "main/signaling/ur_signaling_call_p2p.h"

using ur::device::call_p2p::BeginDescription;
using ur::device::call_p2p::CopyP2PLocalDescription;
using ur::device::call_p2p::IceConfiguration;
using ur::device::call_p2p::LocalDescriptionLength;
using ur::device::call_p2p::PeerApi;
using ur::device::call_p2p::Role;
using ur::device::call_p2p::TransportState;
using ur::device::call_sdp::CopyValidatedP2PRemoteOffer;
using ur::device::call_sdp::MediaMode;
using ur::device::call_sdp::ValidateP2PIceServerUrl;
using ur::device::call_sdp::ValidateP2PRemoteAnswer;
using ur::device::call_sdp::ValidateP2PRemoteOffer;

static const char kVideoOffer[] =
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
    "a=fmtp:96 profile-level-id=42e01f;level-asymmetry-allowed=1;packetization-mode=1\r\n"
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

static const char kVoiceOffer[] =
    "v=0\r\n"
    "o=- 1 1 IN IP4 0.0.0.0\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=group:BUNDLE 2\r\n"
    "a=ice-ufrag:abcd\r\n"
    "a=ice-pwd:abcdefghijklmnopqrstuvwxyz123456\r\n"
    "a=fingerprint:sha-256 00:11:22:33:44:55\r\n"
    "a=setup:actpass\r\n"
    "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=rtpmap:111 opus/48000/2\r\n"
    "a=ssrc:202 cname:audio\r\n"
    "a=sendrecv\r\n"
    "a=mid:2\r\n"
    "a=rtcp-mux\r\n"
    "a=candidate:1 1 UDP 2130706431 192.0.2.10 5000 typ host\r\n";

static int api_step = 0;
static PeerConnectionState peer_state = PEER_CONNECTION_NEW;
static const char kLocalSdp[] = "v=0\r\ns=local\r\n";
static void SetRemote(PeerConnection*, const char* sdp, SdpType type) {
    assert(api_step == 0 && type == SDP_TYPE_OFFER);
    assert(std::strlen(sdp) > 0);
    api_step = 1;
}
static const char* CreateOffer(PeerConnection*) {
    assert(api_step == 0);
    api_step = 3;
    return kLocalSdp;
}
static const char* CreateAnswer(PeerConnection*) {
    assert(api_step == 1);
    api_step = 2;
    return kLocalSdp;
}
static PeerConnectionState GetState(PeerConnection*) { return peer_state; }

int main() {
    const std::string video(kVideoOffer), voice(kVoiceOffer);
    assert(ValidateP2PRemoteOffer(video, MediaMode::Video));
    assert(ValidateP2PRemoteOffer(voice, MediaMode::Voice));
    assert(!ValidateP2PRemoteOffer(video, MediaMode::Voice));
    assert(!ValidateP2PRemoteOffer(voice, MediaMode::Video));
    std::string video_answer(video);
    video_answer.replace(video_answer.find("a=setup:actpass"), 15, "a=setup:active");
    assert(ValidateP2PRemoteAnswer(video_answer, MediaMode::Video));
    assert(!ValidateP2PRemoteAnswer(video, MediaMode::Video));

    std::string libpeer_fmtp(video);
    auto mode_start = libpeer_fmtp.find(";packetization-mode=1");
    libpeer_fmtp.erase(mode_start, std::strlen(";packetization-mode=1"));
    assert(ValidateP2PRemoteOffer(libpeer_fmtp, MediaMode::Video));
    std::string missing_fmtp(video);
    auto fmtp_start = missing_fmtp.find("a=fmtp:96");
    auto fmtp_end = missing_fmtp.find("\r\n", fmtp_start);
    missing_fmtp.erase(fmtp_start, fmtp_end + 2 - fmtp_start);
    assert(!ValidateP2PRemoteOffer(missing_fmtp, MediaMode::Video));
    std::string unsupported_packetization(video);
    auto supported_fmtp = unsupported_packetization.find("packetization-mode=1");
    unsupported_packetization.replace(supported_fmtp, 19, "packetization-mode=0");
    assert(!ValidateP2PRemoteOffer(unsupported_packetization, MediaMode::Video));
    std::string same_ssrc(video);
    same_ssrc.replace(same_ssrc.find("a=ssrc:202"), 10, "a=ssrc:101");
    assert(!ValidateP2PRemoteOffer(same_ssrc, MediaMode::Video));
    assert(!ValidateP2PRemoteOffer(video.substr(0, video.size() - 2), MediaMode::Video));
    std::string nul_sdp(video);
    nul_sdp.insert(nul_sdp.find("a=setup"), 1, '\0');
    assert(!ValidateP2PRemoteOffer(nul_sdp, MediaMode::Video));
    auto no_datachannel = video + "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n";
    assert(!ValidateP2PRemoteOffer(no_datachannel, MediaMode::Video));
    auto voice_plus_video = voice + "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n";
    assert(!ValidateP2PRemoteOffer(voice_plus_video, MediaMode::Voice));

    const std::string prefix = "a=msid-semantic:";
    const auto line255 = prefix + std::string(255 - prefix.size(), 'x');
    const auto line256 = prefix + std::string(256 - prefix.size(), 'x');
    const auto with255 = video.substr(0, video.find("m=video")) + line255 + "\r\n" +
                         video.substr(video.find("m=video"));
    const auto with256 = video.substr(0, video.find("m=video")) + line256 + "\r\n" +
                         video.substr(video.find("m=video"));
    assert(ValidateP2PRemoteOffer(with255, MediaMode::Video));
    assert(!ValidateP2PRemoteOffer(with256, MediaMode::Video));

    std::vector<char> remote(video.size() + 1, 'x');
    assert(CopyValidatedP2PRemoteOffer(video, remote.data(), remote.size(), MediaMode::Video));
    assert(remote[video.size()] == '\0' && std::strlen(remote.data()) == video.size());
    std::vector<char> short_remote(video.size(), 'x');
    assert(!CopyValidatedP2PRemoteOffer(video, short_remote.data(), short_remote.size(),
                                        MediaMode::Video));
    assert(short_remote.front() == 'x');

    IceConfiguration ice;
    assert(ice.Configure("") && ice.configured() && ice.stun_url() == nullptr);
    assert(ice.Configure("stun:192.0.2.1:3478"));
    assert(std::strcmp(ice.stun_url(), "stun:192.0.2.1:3478") == 0);
    assert(!ice.Configure("turn:relay.example.com:3478"));
    assert(!ice.configured() && ice.stun_url() == nullptr);
    assert(ice.ConfigureTurn("turn:relay.example.com:3478", "1900000000:session",
                             "short-lived-credential"));
    assert(ice.configured() && ice.turn_only() && ice.stun_url() == nullptr);
    assert(std::strcmp(ice.ice_url(), "turn:relay.example.com:3478") == 0);
    assert(std::strcmp(ice.username(), "1900000000:session") == 0);
    assert(std::strcmp(ice.credential(), "short-lived-credential") == 0);
    assert(!ice.ConfigureTurn("stun:relay.example.com:3478", "u", "c"));
    assert(!ice.configured());
    assert(!ice.ConfigureTurn("turn:relay.example.com:3478", "", "c"));
    assert(!ice.ConfigureTurn("turn:relay.example.com:3478", "bad\nuser", "c"));
    assert(!ice.ConfigureTurn("turn:relay.example.com:3478", "u", "bad\rcred"));
    assert(ValidateP2PIceServerUrl("turn:relay.example.com:3478"));
    assert(!ValidateP2PIceServerUrl("turns:relay.example.com:5349"));
    assert(!ValidateP2PIceServerUrl("turn:relay.example.com:3478?transport=udp"));
    assert(!ValidateP2PIceServerUrl("stun:server.example.com"));
    assert(!ValidateP2PIceServerUrl("stuns:server.example.com:5349"));
    assert(!ValidateP2PIceServerUrl("stun:[2001:db8::1]:3478"));
    assert(!ValidateP2PIceServerUrl("turns:relay.example.com:5349"));

    const auto fake_pc = reinterpret_cast<PeerConnection*>(static_cast<uintptr_t>(1));
    const PeerApi api{SetRemote, CreateOffer, CreateAnswer, GetState};
    const char* local = kVideoOffer;
    std::vector<char> answerer_buffer(video.size() + 1, 'x');
    assert(!BeginDescription(fake_pc, MediaMode::Video, Role::Answerer, false, video,
                             answerer_buffer.data(), answerer_buffer.size(), api, &local));
    assert(local == nullptr && api_step == 0);
    assert(BeginDescription(fake_pc, MediaMode::Video, Role::Answerer, true, video,
                            answerer_buffer.data(), answerer_buffer.size(), api, &local));
    assert(api_step == 2 && local == kLocalSdp && answerer_buffer[video.size()] == '\0');
    api_step = 0;
    std::vector<char> voice_buffer(voice.size() + 1, 'x');
    assert(BeginDescription(fake_pc, MediaMode::Voice, Role::Answerer, true, voice,
                            voice_buffer.data(), voice_buffer.size(), api, &local));
    assert(api_step == 2);
    api_step = 0;
    assert(BeginDescription(fake_pc, MediaMode::Video, Role::Offerer, true, {}, nullptr, 0,
                            api, &local));
    assert(api_step == 3);
    std::size_t local_length = 0;
    assert(LocalDescriptionLength(local, &local_length));
    assert(local_length == std::strlen(kLocalSdp));
    std::vector<char> unterminated(ur::device::call_sdp::kMaxOfferBytes + 1, 'x');
    assert(!LocalDescriptionLength(unterminated.data(), &local_length));

    const char kLocalVideo[] =
        "v=0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=fmtp:96 profile-level-id=42e01f;level-asymmetry-allowed=1\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n";
    const std::size_t patched_size = std::strlen(kLocalVideo) + sizeof(";packetization-mode=1") - 1;
    std::vector<char> patched(patched_size + 1, 'x');
    assert(CopyP2PLocalDescription(kLocalVideo, MediaMode::Video, patched.data(),
                                   patched.size(), &local_length));
    assert(local_length == patched_size && patched[local_length] == '\0');
    assert(std::string(patched.data()).find("level-asymmetry-allowed=1;packetization-mode=1") !=
           std::string::npos);
    const char kLocalVoice[] = "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n";
    std::vector<char> voice_out(sizeof(kLocalVoice), 'x');
    assert(CopyP2PLocalDescription(kLocalVoice, MediaMode::Voice, voice_out.data(),
                                   voice_out.size(), &local_length));
    assert(local_length == std::strlen(kLocalVoice));
    assert(std::string(voice_out.data()).find("packetization-mode") == std::string::npos);

    peer_state = PEER_CONNECTION_CHECKING;
    assert(TransportState(fake_pc, api) == PEER_CONNECTION_CHECKING);
    peer_state = PEER_CONNECTION_CONNECTED;
    assert(TransportState(fake_pc, api) == PEER_CONNECTION_CONNECTED);
}
'''
        with tempfile.TemporaryDirectory() as temp_dir:
            cpp = Path(temp_dir) / "call_sdp_test.cc"
            binary = Path(temp_dir) / "call_sdp_test"
            cpp.write_text(source)
            subprocess.run(
                [
                    compiler,
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    str(ROOT),
                    "-I",
                    str(ROOT.parent / "device-runtime/include"),
                    "-I",
                    str(ROOT / "components/libpeer_src/src"),
                    str(cpp),
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            subprocess.run([str(binary)], check=True)

    def test_real_libpeer_sdp_builder_output_passes_offer_answer_validation(self):
        c_compiler = shutil.which("cc")
        cpp_compiler = shutil.which("g++") or shutil.which("clang++")
        self.assertIsNotNone(c_compiler, "C compiler required for the libpeer SDP generator")
        self.assertIsNotNone(cpp_compiler, "C++ compiler required for SDP validation")
        peer_connection = (ROOT / "components/libpeer_src/src/peer_connection.c").read_text()
        setup_match = re.search(
            r"static char\* peer_connection_dtls_role_setup_value\(DtlsSrtpRole d\) \{\s*"
            r"return d == DTLS_SRTP_ROLE_SERVER \? \"([^\"]+)\" : \"([^\"]+)\";\s*\}",
            peer_connection,
        )
        self.assertIsNotNone(setup_match, "read DTLS setup mapping from libpeer source")
        server_setup, client_setup = setup_match.groups()

        source = r'''#include <cassert>
#include <cstring>
#include <string>
#include "ur/device/call_p2p_sdp.hpp"
extern "C" {
#include "address.h"
#include "agent.h"
#include "ice.h"
#include "sdp.h"
}
using ur::device::call_sdp::MediaMode;
using ur::device::call_sdp::ValidateP2PRemoteAnswer;
using ur::device::call_sdp::ValidateP2PRemoteOffer;

static std::string Build(bool video, const char* setup) {
    char sdp[CONFIG_SDP_BUFFER_SIZE] = {};
    sdp_create(sdp, video ? 1 : 0, 1, 0);
    sdp_append(sdp, "a=ice-ufrag:abcd");
    sdp_append(sdp, "a=ice-pwd:abcdefghijklmnopqrstuvwxyz123456");
    sdp_append(sdp, "a=fingerprint:sha-256 00:11:22:33:44:55");
    sdp_append(sdp, "%s", setup);
    if (video)
        sdp_append_h264(sdp);
    sdp_append_opus(sdp);
    Address address{};
    assert(addr_from_string("192.0.2.10", &address) == 1);
    addr_set_port(&address, 5000);
    IceCandidate candidate{};
    ice_candidate_create(&candidate, 1, ICE_CANDIDATE_TYPE_HOST, &address);
    Agent agent{};
    agent.local_candidates[0] = candidate;
    agent.local_candidates_count = 1;
    char local_description[1024] = {};
    agent_get_local_description(&agent, local_description, sizeof(local_description));
    sdp_append(sdp, "%s", local_description);
    return sdp;
}

int main(int argc, char** argv) {
    assert(argc == 4);
    const std::string offer = Build(true, argv[1]);
    const std::string actpass_offer = Build(true, argv[3]);
    const std::string answer = Build(true, argv[2]);
    const std::string voice_offer = Build(false, argv[1]);
    assert(offer.find("a=fmtp:96 profile-level-id=42e01f;level-asymmetry-allowed=1\r\n") != std::string::npos);
    assert(offer.find("a=fmtp:96 ", offer.find("a=fmtp:96 ") + 1) == std::string::npos);
    assert(offer.find("a=fmtp:111") == std::string::npos);
    assert(offer.find("a=ssrc:1 cname:webrtc-h264") != std::string::npos);
    assert(offer.find("a=ssrc:6 cname:webrtc-opus") != std::string::npos);
    assert(offer.find("a=candidate:1 1 UDP ") != std::string::npos);
    assert(ValidateP2PRemoteOffer(offer, MediaMode::Video));
    assert(ValidateP2PRemoteOffer(actpass_offer, MediaMode::Video));
    assert(ValidateP2PRemoteAnswer(answer, MediaMode::Video));
    assert(ValidateP2PRemoteOffer(voice_offer, MediaMode::Voice));
    const std::string active_offer = Build(true, "a=setup:active");
    const std::string passive_answer = Build(true, "a=setup:passive");
    assert(!ValidateP2PRemoteOffer(active_offer, MediaMode::Video));
    assert(!ValidateP2PRemoteAnswer(passive_answer, MediaMode::Video));
}
'''
        with tempfile.TemporaryDirectory() as temp_dir:
            temp = Path(temp_dir)
            cpp = temp / "libpeer_sdp_test.cc"
            cpp.write_text(source)
            objects = []
            for name in ("sdp", "ice", "address", "agent"):

                obj = temp / f"{name}.o"
                subprocess.run(
                    [
                        c_compiler,
                        "-std=c11",
                        "-ffunction-sections",
                        "-fdata-sections",
                        "-I",
                        str(ROOT / "components/libpeer_src/src"),
                        "-c",
                        str(ROOT / f"components/libpeer_src/src/{name}.c"),
                        "-o",
                        str(obj),
                    ],
                    check=True,
                )
                objects.append(str(obj))
            binary = temp / "libpeer_sdp_test"
            subprocess.run(
                [
                    cpp_compiler,
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wl,--gc-sections",
                    "-I",
                    str(ROOT),
                    "-I",
                    str(ROOT.parent / "device-runtime/include"),
                    "-I",
                    str(ROOT / "components/libpeer_src/src"),
                    str(cpp),
                    *objects,
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            subprocess.run([str(binary), server_setup, client_setup, "a=setup:actpass"], check=True)

    def test_peer_media_routes_roles_and_applies_selected_ice(self):
        source = (ROOT / "main/signaling/ur_signaling_call.cc").read_text()
        self.assertIn("bool configure_p2p_ice(std::string_view ice_server_url) override", source)
        self.assertIn("bool begin_p2p(ur::device::CallP2PMode mode", source)
        self.assertIn("p2p_ice_.stun_url()", source)
        self.assertIn("bool configure_p2p_turn_ice(std::string_view turn_url", source)
        self.assertIn("config.ice_relay_only = 1", source)
        self.assertIn("AssignValidatedP2POffer(", source)

    def test_relay_path_still_uses_existing_offer_and_answer(self):
        source = (ROOT / "main/signaling/ur_signaling_call.cc").read_text()
        self.assertIn("peer_connection_create_offer(pc_)", source)
        self.assertIn("SDP_TYPE_ANSWER", source)


if __name__ == "__main__":
    unittest.main()
