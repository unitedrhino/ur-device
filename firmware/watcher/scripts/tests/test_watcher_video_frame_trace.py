"""验证Watcher逐帧APP15标记、边界与有界会话账本的生产实现。"""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
JPEG_B64 = (
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAYEBQYFBAYGBQYHBwYIChAKCgkJChQODwwQFxQYGBcUFhYa"
    "HSUfGhsjHBYWICwgIyYnKSopGR8tMC0oMCUoKSj/2wBDAQcHBwoIChMKChMoGhYaKCgoKCgoKCgoKCgo"
    "KCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCj/wAARCAACAAIDASIAAhEBAxEB/8QA"
    "HwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIh"
    "MUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVW"
    "V1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx"
    "8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEBAQAAAAAAAAECAwQFBgcI"
    "CQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRCh"
    "YkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImK"
    "kpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6"
    "/9oADAMBAAIRAxEAPwDGooor9JPz8//Z"
)

PROGRAM = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string>
#include <vector>
#include "watcher_video_frame_trace.h"
#include "watcher_call_jpeg.h"

// Base64Value 将固定测试夹具字符映射为六位编码值。
static int Base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// DecodeBase64 在C++夹具中恢复固定JPEG字节，测试不依赖图像处理库。
static std::vector<uint8_t> DecodeBase64(const char* text) {
    std::vector<uint8_t> bytes;
    uint32_t bits_value = 0;
    int bits = 0;
    for (; *text && *text != '='; ++text) {
        const int value = Base64Value(*text);
        if (value < 0) continue;
        bits_value = (bits_value << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(static_cast<uint8_t>(bits_value >> bits));
        }
    }
    return bytes;
}

// ValidJpeg 返回真实2×2 JPEG，用来核对诊断段前后帧头一致且正文无损。
static std::vector<uint8_t> ValidJpeg() {
    return DecodeBase64("JPEG_B64_LITERAL");
}

// BoundedJpeg 生成仅用于精确字节上限检查的有界SOI/EOI容器。
static std::vector<uint8_t> BoundedJpeg(size_t size) {
    std::vector<uint8_t> bytes(size, 0x11);
    bytes[0] = 0xff; bytes[1] = 0xd8;
    bytes[size - 2] = 0xff; bytes[size - 1] = 0xd9;
    return bytes;
}

// TestMarkerRoundTrip 验证APP15格式、CRC、SOF尺寸兼容和原始JPEG逐字节复原。
static void TestMarkerRoundTrip() {
    using namespace watcher::video_trace;
    auto original = ValidJpeg();
    int width = 0, height = 0;
    assert(WatcherRomJpegDimensions(original, width, height));
    assert(width == 2 && height == 2);
    const FrameTag source{0x1122334455667788ULL, 123456789ULL, 42, true};
    auto tagged = original;
    assert(AttachFrameTag(tagged, source) == TagStatus::kValid);
    assert(tagged.size() == original.size() + kTagBytes);
    assert(tagged[2] == 0xff && tagged[3] == 0xef && tagged[4] == 0 && tagged[5] == 0x22);
    assert(WatcherRomJpegDimensions(tagged, width, height));
    assert(width == 2 && height == 2);
    assert(AttachFrameTag(tagged, source) == TagStatus::kPresent);
    assert(tagged.size() == original.size() + kTagBytes);
    FrameTag received;
    assert(ExtractFrameTag(tagged, received) == TagStatus::kValid);
    assert(received.valid && received.session_id == source.session_id);
    assert(received.frame_id == source.frame_id && received.camera_take_us == source.camera_take_us);
    assert(tagged == original);

    auto bad_crc = original;
    assert(AttachFrameTag(bad_crc, source) == TagStatus::kValid);
    bad_crc[2 + kTagBytes - 1] ^= 1;
    assert(ExtractFrameTag(bad_crc, received) == TagStatus::kMalformed);
    assert(!received.valid && bad_crc == original);

    auto bad_length = original;
    assert(AttachFrameTag(bad_length, source) == TagStatus::kValid);
    bad_length[5] = 0x21;
    assert(ExtractFrameTag(bad_length, received) == TagStatus::kMalformed);
    assert(bad_length == original);

    auto other_app = original;
    const uint8_t app15[] = {0xff, 0xef, 0, 6, 'O', 'T', 'H', 'R'};
    other_app.insert(other_app.begin() + 2, std::begin(app15), std::end(app15));
    const auto unchanged = other_app;
    assert(ExtractFrameTag(other_app, received) == TagStatus::kAbsent);
    assert(other_app == unchanged);
    assert(WatcherRomJpegDimensions(other_app, width, height));
}

// TestMalformedAndLimits 覆盖损坏边界、截断标记及48KiB标记前后上限。
static void TestMalformedAndLimits() {
    using namespace watcher::video_trace;
    const FrameTag tag{0x8877665544332211ULL, 99, 7, true};
    FrameTag parsed;
    const std::vector<uint8_t> too_short = {0xff, 0xd8, 0xff};
    auto short_copy = too_short;
    assert(AttachFrameTag(short_copy, tag) == TagStatus::kInvalidJpeg);
    assert(short_copy == too_short);
    auto no_soi = ValidJpeg();
    no_soi[0] = 0;
    const auto no_soi_copy = no_soi;
    assert(AttachFrameTag(no_soi, tag) == TagStatus::kInvalidJpeg);
    assert(no_soi == no_soi_copy);
    auto no_eoi = ValidJpeg();
    no_eoi.resize(no_eoi.size() - 2);
    assert(AttachFrameTag(no_eoi, tag) == TagStatus::kInvalidJpeg);

    std::vector<uint8_t> truncated = {0xff,0xd8,0xff,0xef,0,0x22,'U','R','V','T',0xff,0xd9};
    assert(ExtractFrameTag(truncated, parsed) == TagStatus::kMalformed);
    assert(truncated.size() == 12);

    auto exactly_max = BoundedJpeg(kMaxJpegBytes - kTagBytes);
    assert(AttachFrameTag(exactly_max, tag) == TagStatus::kValid);
    assert(exactly_max.size() == kMaxJpegBytes);
    assert(ExtractFrameTag(exactly_max, parsed) == TagStatus::kValid);
    assert(exactly_max.size() == kMaxJpegBytes - kTagBytes);

    auto too_large = BoundedJpeg(kMaxJpegBytes - kTagBytes + 1);
    const auto too_large_copy = too_large;
    assert(AttachFrameTag(too_large, tag) == TagStatus::kTooLarge);
    assert(too_large == too_large_copy);
    auto receive_over_limit = BoundedJpeg(kMaxJpegBytes + 1);
    assert(ExtractFrameTag(receive_over_limit, parsed) == TagStatus::kTooLarge);
}

// TestLedgerAssociationAndSessionIsolation 覆盖双向帧键、阶段时刻、旧会话拒绝及环形上限。
static void TestLedgerAssociationAndSessionIsolation() {
    using namespace watcher::video_trace;
    auto& ledger = Ledger::Instance();
    assert(ledger.Arm(0x1111));
    FrameTag outgoing;
    assert(ledger.MakeOutbound(99, 1000, outgoing));
    ledger.RecordSend(outgoing, true, 2000, 2, 2, 1, 1100, 1300);
    assert(!ledger.Arm(0x2222));
    ledger.BeginCall(0xaaaa);
    assert(ledger.GetStatus().records == 0);
    assert(ledger.MakeOutbound(42, 2000, outgoing));
    ledger.RecordSend(outgoing, true, 2010, 3, 2, 3, 2100, 2600);

    const FrameTag incoming{0xbbbb, 3000, 7, true};
    assert(ledger.RecordReceive(incoming, 2048, 4000));
    const FrameTag old_session{0xcccc, 3001, 8, true};
    assert(!ledger.RecordReceive(old_session, 1800, 4010));
    ledger.RecordQueueSubmit(incoming, 4100);
    ledger.RecordQueueOverwrite(incoming, 4150);
    ledger.RecordDecodeStart(incoming, 4200);
    ledger.RecordDecodeFinish(incoming, 3, 4300);
    ledger.RecordUiCallback(incoming, 4400);
    ledger.RecordUiPending(incoming, 4500);
    ledger.SetDisplayFrame(incoming, 4600);
    ledger.RecordLcdRenderStart(4700);
    ledger.RecordLcdDmaComplete(4800, 4900);

    TraceStatus status = ledger.GetStatus();
    assert(status.records == 2 && status.local_session_id == 0xaaaa);
    assert(status.remote_session_id == 0xbbbb);
    assert(status.counters[static_cast<uint8_t>(Counter::kRemoteSessionMismatches)] == 1);
    FrameRecord tx, rx;
    assert(ledger.CopyRecord(0, tx) && ledger.CopyRecord(1, rx));
    assert(tx.direction == 0 && tx.session_id == outgoing.session_id && tx.frame_id == 42);
    assert(tx.send_result == 3 && tx.fragments == 3 && tx.fragments_sent == 2);
    assert(rx.direction == 1 && rx.session_id == incoming.session_id && rx.frame_id == 7);
    assert(rx.receive_complete_us == 4000 && rx.queue_submit_us == 4100);
    assert(rx.queue_overwritten_us == 4150 && rx.decode_started_us == 4200);
    assert(rx.decode_finished_us == 4300 && rx.decode_result == 3);
    assert(rx.ui_callback_us == 4400 && rx.ui_pending_us == 4500 && rx.ui_committed_us == 4600);
    assert(rx.lcd_render_started_us == 4700 && rx.lcd_flush_started_us == 4800);
    assert(rx.lcd_dma_complete_us == 4900);

    const FrameTag second{0xbbbb, 5000, 8, true};
    const FrameTag third{0xbbbb, 5001, 9, true};
    assert(ledger.RecordReceive(second, 100, 5100));
    assert(ledger.RecordReceive(third, 100, 5101));
    ledger.SetDisplayFrame(second, 5200);
    ledger.RecordRefreshReady(5250);  // 无渲染时的空刷新不能归因于待显示帧。
    ledger.SetDisplayFrame(third, 5300);
    FrameRecord second_row, third_row;
    assert(ledger.CopyRecord(2, second_row));
    assert(second_row.ui_result == 3 && second_row.ui_committed_us == 5200);
    assert(second_row.refresh_ready_us == 0);
    assert(ledger.GetStatus().counters[static_cast<uint8_t>(Counter::kDisplayOverwrites)] == 1);
    ledger.RecordLcdRenderStart(5400);
    ledger.RecordFlushTiming(false, true, 5410);
    ledger.RecordFlushTiming(false, false, 5420);
    ledger.RecordFlushTiming(true, true, 5430);
    ledger.RecordFlushTiming(true, false, 5460);
    ledger.RecordFlushTiming(false, true, 5470);
    ledger.RecordFlushTiming(false, false, 5480);
    ledger.RecordDirectDrawTime(5410, 5420);
    ledger.RecordDirectDrawTime(5460, 5480);
    ledger.RecordRefreshReady(5500);
    assert(ledger.CopyRecord(3, third_row));
    assert(third_row.lcd_render_started_us == 5400 && third_row.refresh_ready_us == 5500);
    assert(third_row.flush_callback_total_us == 20 && third_row.flush_wait_total_us == 30);
    assert(third_row.draw_direct_total_us == 30);
    assert(third_row.lcd_dma_complete_us == 0);

    ledger.EndCall();
    status = ledger.GetStatus();
    assert(!status.in_call && status.records == 4);
    assert(ledger.Stop());
    assert(!ledger.GetStatus().armed);

    assert(ledger.Arm(0xeeee));
    for (uint32_t frame = 1; frame <= kRecordCapacity + 1; ++frame) {
        FrameTag row;
        assert(ledger.MakeOutbound(frame, frame * 1000ULL, row));
        ledger.RecordSend(row, false, 100, 1, 1, 1, frame * 1000ULL, frame * 1000ULL + 1);
    }
    status = ledger.GetStatus();
    assert(status.records == kRecordCapacity);
    assert(status.counters[static_cast<uint8_t>(Counter::kRecordOverwrites)] == 1);
    FrameRecord oldest;
    assert(ledger.CopyRecord(0, oldest) && oldest.frame_id == 2);
    assert(ledger.Stop());
}

// TestConcurrentStopConsistency 验证停录/换通话与阶段写入并发时记录不越过冻结边界。
static void TestConcurrentStopConsistency() {
    using namespace watcher::video_trace;
    auto& ledger = Ledger::Instance();
    assert(ledger.Arm(0x7777));
    FrameTag tag;
    assert(ledger.MakeOutbound(11, 1, tag));
    // 停止后，锁内重查必须拒绝锁外通过入口检查的迟到发送与接收。
    assert(ledger.Stop());
    ledger.RecordSend(tag, true, 10, 1, 1, 1, 2, 3);
    const FrameTag late{0x9999, 4, 12, true};
    assert(!ledger.RecordReceive(late, 10, 5));
    auto status = ledger.GetStatus();
    assert(!status.armed && !status.in_call && status.records == 0);

    // 布防关闭写入口后清零，随后接收的新会话号不能携带旧通话状态。
    assert(ledger.Arm(0x8888));
    ledger.Count(Counter::kVideoGateSkipped);
    ledger.BeginCall(0xaaaa);
    status = ledger.GetStatus();
    assert(status.in_call && status.local_session_id == 0xaaaa);
    assert(status.counters[static_cast<uint8_t>(Counter::kVideoGateSkipped)] == 0);
    const FrameTag first_remote{0xbbbb, 6, 13, true};
    assert(ledger.RecordReceive(first_remote, 20, 7));
    ledger.EndCall();
    const FrameTag after_end{0xbbbb, 8, 14, true};
    assert(!ledger.RecordReceive(after_end, 20, 9));
    status = ledger.GetStatus();
    assert(!status.in_call && status.remote_session_id == 0xbbbb);
    assert(status.records == 1);
    assert(ledger.Stop());
}

// main 依次执行格式边界、恶意输入及本地账本关联断言。
int main() {
    TestMarkerRoundTrip();
    TestMalformedAndLimits();
    TestLedgerAssociationAndSessionIsolation();
    TestConcurrentStopConsistency();
}
'''


class WatcherVideoFrameTraceTest(unittest.TestCase):
    """编译并执行APP15、48KiB边界、远端会话隔离和逐帧阶段关联。"""

    def test_production_marker_and_ledger(self):
        """运行生产标记与账本代码，启用ASan/UBSan覆盖越界和关联错误。"""
        compiler = shutil.which("g++") or shutil.which("clang++")
        self.assertIsNotNone(compiler)
        temp_root = ROOT.parents[1] / ".temp"
        temp_root.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=temp_root, prefix="watcher-video-trace-") as directory:
            work = Path(directory)
            (work / "esp_heap_caps.h").write_text(
                "#pragma once\n#include <cstdlib>\n"
                "#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n"
                "inline void* heap_caps_calloc(size_t n,size_t s,int) { return std::calloc(n,s); }\n"
            )
            source = work / "main.cc"
            source.write_text(PROGRAM.replace("JPEG_B64_LITERAL", JPEG_B64))
            binary = work / "video-trace-test"
            compiled = subprocess.run(
                [
                    compiler,
                    "-std=c++17",
                    "-pthread",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    "-I" + str(work),
                    "-I" + str(ROOT / "main/boards/sensecap-watcher"),
                    "-I" + str(ROOT / "main/signaling"),
                    str(source),
                    "-o",
                    str(binary),
                ],
                text=True,
                capture_output=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            result = subprocess.run([str(binary)], capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))

    def test_diagnostic_is_gated_and_stages_are_wired(self):
        """检查默认关闭门禁及发送、收帧、解码、UI和LCD埋点均连接到生产路径。"""
        kconfig = (ROOT / "main/Kconfig.projbuild").read_text()
        build_script = (ROOT / "build-watcher.sh").read_text()
        call = (ROOT / "main/signaling/ur_signaling_call.cc").read_text()
        jpeg_output = (ROOT / "main/signaling/ur_signaling_call_jpeg.h").read_text()
        ui = (ROOT / "main/boards/sensecap-watcher/watcher_call_ui.cc").read_text()
        lcd = (ROOT / "main/display/lcd_display.cc").read_text()
        console = (ROOT / "main/boards/sensecap-watcher/sensecap_watcher.cc").read_text()
        self.assertIn("config UR_VIDEO_FRAME_TRACE", kconfig)
        self.assertIn("default n", kconfig[kconfig.index("config UR_VIDEO_FRAME_TRACE"):])
        self.assertIn('ENABLE_UR_VIDEO_FRAME_TRACE="${ENABLE_UR_VIDEO_FRAME_TRACE:-0}"', build_script)
        self.assertIn("AttachFrameTag(image, trace_tag)", call)
        self.assertIn("ExtractFrameTag(image, received_tag)", call)
        self.assertIn("RecordReceive(received_tag", call)
        self.assertIn("RecordQueueOverwrite", jpeg_output)
        self.assertIn("RecordDecodeFinish(trace_tag, 3", jpeg_output)
        self.assertIn("RecordUiPending(trace_tag", ui)
        self.assertIn("SetDisplayFrame(trace_tag", ui)
        self.assertIn("RecordLcdDmaComplete", lcd)
        self.assertIn("RecordRefreshReady", lcd)
        self.assertLess(lcd.index("RecordRefreshReady"), lcd.index("if (full_frame) {"))
        self.assertIn('"sig_video_trace"', console)


if __name__ == "__main__":
    unittest.main()
