import importlib.util
import json
import shutil
import struct
import subprocess
import tempfile
import unittest
import wave
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "extract_afe_pair_trace", ROOT / "scripts/extract_afe_pair_trace.py"
)
extractor = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(extractor)


class WatcherCallHowlHostTest(unittest.TestCase):
    """用替身Howl库在主机上验证流式组帧、延迟、重置和失败回退。"""

    @classmethod
    def setUpClass(cls):
        """只要求主机C++编译器；替身库在测试目录内生成。"""
        cls.compiler = shutil.which("g++") or shutil.which("clang++")
        if cls.compiler is None:
            raise unittest.SkipTest("需要主机C++编译器执行Howl流式替身测试")

    def run_harness(self, harness_source: str, stub_extra: str = "") -> str:
        """编译并运行替身Howl库加被测头文件，返回程序输出。"""
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            stubs = temp / "stubs"
            stubs.mkdir()
            (stubs / "esp_log.h").write_text(
                "#pragma once\n#include <cstdio>\n"
                "#define ESP_LOGE(tag, fmt, ...) printf(\"E %s \" fmt \"\\n\", tag, ##__VA_ARGS__)\n"
                "#define ESP_LOGI(tag, fmt, ...) printf(\"I %s \" fmt \"\\n\", tag, ##__VA_ARGS__)\n"
            )
            (stubs / "esp_heap_caps.h").write_text(
                "#pragma once\n#include <cstdlib>\n"
                "#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n"
                "// 测试替身按请求长度分配普通主机堆。\n"
                "inline void* heap_caps_malloc(std::size_t size, int) { return std::malloc(size); }\n"
            )
            (stubs / "esp_ae_types.h").write_text(
                "#pragma once\n#include <cstdint>\n"
                "typedef void* esp_ae_sample_t;\ntypedef int esp_ae_err_t;\n"
                "enum : esp_ae_err_t { ESP_AE_ERR_OK = 0, ESP_AE_ERR_MEM_LACK = 1,\n"
                "                      ESP_AE_ERR_INVALID_PARAMETER = 2 };\n"
            )
            (stubs / "esp_ae_howl.h").write_text(
                "#pragma once\n#include \"esp_ae_types.h\"\n#include <cstddef>\n"
                "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
                "typedef struct { uint32_t sample_rate; uint8_t channel;\n"
                "                 uint8_t bits_per_sample; float papr_th; float phpr_th;\n"
                "                 float pnpr_th; float imsd_th; bool enable_imsd; }\n"
                "    esp_ae_howl_cfg_t;\n"
                "typedef void* esp_ae_howl_handle_t;\n"
                "// 替身记录帧长并在处理时按主测试逻辑响应。\n"
                "esp_ae_err_t esp_ae_howl_open(esp_ae_howl_cfg_t* cfg,\n"
                "                              esp_ae_howl_handle_t* handle);\n"
                "esp_ae_err_t esp_ae_howl_get_frame_size(esp_ae_howl_handle_t handle,\n"
                "                                        uint32_t* frame_size);\n"
                "esp_ae_err_t esp_ae_howl_process(esp_ae_howl_handle_t handle,\n"
                "                                 esp_ae_sample_t in_samples,\n"
                "                                 esp_ae_sample_t out_samples);\n"
                "esp_ae_err_t esp_ae_howl_reset(esp_ae_howl_handle_t handle);\n"
                "void esp_ae_howl_close(esp_ae_howl_handle_t handle);\n"
                "#ifdef __cplusplus\n}\n#endif\n"
            )
            stub = temp / "howl_stub.cc"
            stub_extra_path = temp / "howl_stub_extra.cc"
            stub_extra_path.write_text(stub_extra)
            stub.write_text(
                "#include \"esp_ae_howl.h\"\n#include <cstdlib>\n#include <cstring>\n"
                "int g_process_calls = 0;\n"
                "struct StubHowl {\n"
                "    uint32_t frame_bytes = 0;\n"
                "    unsigned process_calls = 0;\n"
                "    bool fail_process = false;\n"
                "};\n"
                "esp_ae_err_t esp_ae_howl_open(esp_ae_howl_cfg_t* cfg,\n"
                "                              esp_ae_howl_handle_t* handle) {\n"
                "    if (cfg == nullptr || handle == nullptr || cfg->sample_rate != 16000 ||\n"
                "        cfg->channel != 1 || cfg->bits_per_sample != 16)\n"
                "        return ESP_AE_ERR_INVALID_PARAMETER;\n"
                "    if (cfg->papr_th <= 0.0f || cfg->phpr_th <= 0.0f || cfg->pnpr_th <= 0.0f)\n"
                "        return ESP_AE_ERR_INVALID_PARAMETER;\n"
                "    auto* state = new StubHowl();\n"
                "    state->frame_bytes = 512 * cfg->channel * (cfg->bits_per_sample / 8);\n"
                "    *handle = state;\n"
                "    return ESP_AE_ERR_OK;\n"
                "}\n"
                "esp_ae_err_t esp_ae_howl_get_frame_size(esp_ae_howl_handle_t handle,\n"
                "                                        uint32_t* frame_size) {\n"
                "    auto* state = static_cast<StubHowl*>(handle);\n"
                "    if (state == nullptr || frame_size == nullptr)\n"
                "        return ESP_AE_ERR_INVALID_PARAMETER;\n"
                "    *frame_size = state->frame_bytes;\n"
                "    return ESP_AE_ERR_OK;\n"
                "}\n"
                "esp_ae_err_t esp_ae_howl_process(esp_ae_howl_handle_t handle,\n"
                "                                 esp_ae_sample_t in_samples,\n"
                "                                 esp_ae_sample_t out_samples) {\n"
                "    auto* state = static_cast<StubHowl*>(handle);\n"
                "    if (state == nullptr || in_samples == nullptr || out_samples == nullptr)\n"
                "        return ESP_AE_ERR_INVALID_PARAMETER;\n"
                "extern bool g_fail_next __attribute__((weak));\n"
                "    if (&g_fail_next != nullptr && g_fail_next) {\n"
                "        g_fail_next = false;\n"
                "        return ESP_AE_ERR_INVALID_PARAMETER;\n"
                "    }\n"
                "    ++state->process_calls; ++g_process_calls;\n"
                "    auto* input = static_cast<int16_t*>(in_samples);\n"
                "    auto* output = static_cast<int16_t*>(out_samples);\n"
                "    for (unsigned i = 0; i < 512; ++i) output[i] = input[i] * 2;\n"
                "    return ESP_AE_ERR_OK;\n"
                "}\n"
                "esp_ae_err_t esp_ae_howl_reset(esp_ae_howl_handle_t handle) {\n"
                "    return handle == nullptr ? ESP_AE_ERR_INVALID_PARAMETER : ESP_AE_ERR_OK;\n"
                "}\n"
                "void esp_ae_howl_close(esp_ae_howl_handle_t handle) {\n"
                "    delete static_cast<StubHowl*>(handle);\n"
                "}\n"
            )
            source = temp / "watcher_call_howl_host.cc"
            source.write_text(harness_source)
            binary = temp / "watcher_call_howl_host"
            compile_result = subprocess.run(
                [self.compiler, "-std=gnu++23", "-fno-exceptions", "-fno-rtti", "-Wall",
                 "-Wextra", "-Werror", "-pthread",
                 "-DCONFIG_UR_HOWL_SUPPRESS_EXP=1",
                 "-I", str(stubs), "-I", str(ROOT / "main/signaling"),
                 str(source), str(stub), str(stub_extra_path), "-o", str(binary)],
                check=False, capture_output=True, text=True, timeout=60)
            self.assertEqual(compile_result.returncode, 0,
                             compile_result.stdout + compile_result.stderr)
            run_result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=30)
            self.assertEqual(run_result.returncode, 0,
                             run_result.stdout + run_result.stderr)
            return run_result.stdout + run_result.stderr

    HARNESS = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "watcher_call_howl.h"

// FeedBlocks 按给定块长把连续编号样本送入抑制器，返回全部输出样本。
static std::vector<std::int16_t> FeedBlocks(WatcherCallHowlSuppressor& howl,
                                            std::vector<int> block_lengths) {
    std::vector<std::int16_t> output;
    std::int16_t sample = 0;
    for (const auto length : block_lengths) {
        std::vector<std::int16_t> pcm(static_cast<std::size_t>(length));
        for (auto& value : pcm) value = sample++;
        howl.Process(pcm);
        output.insert(output.end(), pcm.begin(), pcm.end());
    }
    return output;
}

// main 验证512样本固定延迟、真正调用处理函数和会话隔离。
int main() {
    extern int g_process_calls;
    WatcherCallHowlSuppressor howl;
    const auto irregular = FeedBlocks(howl, {320, 320, 320, 320, 320, 320});
    assert(irregular.size() == 1920);
    assert(g_process_calls == 3);
    for (std::size_t i = 0; i < irregular.size(); ++i) {
        const auto expected = i < 512 ? 0 : static_cast<std::int16_t>((i - 512) * 2);
        assert(irregular[i] == expected);
    }
    assert(howl.Active());

    howl.Reset();
    const int calls_before = g_process_calls;
    const auto restart = FeedBlocks(howl, {311, 509, 320, 320});
    assert(restart.size() == 1460);
    assert(g_process_calls - calls_before == 2);
    for (std::size_t i = 0; i < restart.size(); ++i) {
        const auto expected = i < 512 ? 0 : static_cast<std::int16_t>((i - 512) * 2);
        assert(restart[i] == expected);
    }

    std::vector<std::int16_t> empty;
    howl.Process(empty);
    assert(howl.Active());
    howl.Reset();
    const auto aligned = FeedBlocks(howl, {512, 512});
    assert(aligned.size() == 1024);
    for (std::size_t i = 0; i < aligned.size(); ++i) {
        const auto expected = i < 512 ? 0 : static_cast<std::int16_t>((i - 512) * 2);
        assert(aligned[i] == expected);
    }
    printf("howl streaming ok\n");
}
'''

    def test_streaming_framing_reset_and_delay_semantics(self):
        """替身库验证多入块重组、顺序保持、重置隔离与启动延迟日志。"""
        output = self.run_harness(self.HARNESS)
        self.assertIn("howl enabled frames=512 startup_delay_ms=32", output)
        self.assertIn("howl streaming ok", output)

    FAILURE_HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "watcher_call_howl.h"

// main 让替身在首次process时失败，验证回退直通且不复活句柄。
int main() {
    extern void stub_fail_next_process();
    stub_fail_next_process();

    WatcherCallHowlSuppressor howl;
    std::vector<std::int16_t> pcm(512, 0x1234);
    howl.Process(pcm);
    // 处理失败后立即回退直通：样本保持原值，且不再声称启用。
    assert(!howl.Active());
    for (const auto sample : pcm) assert(sample == 0x1234);

    // 后续输入同样直通，不重试打开。
    std::vector<std::int16_t> again(320, 0x5678);
    howl.Process(again);
    assert(!howl.Active());
    for (const auto sample : again) assert(sample == 0x5678);

    // Reset 后允许重新初始化；替身不再注入失败，流式语义恢复。
    howl.Reset();
    std::vector<std::int16_t> fresh(320);
    for (std::size_t i = 0; i < fresh.size(); ++i) fresh[i] = static_cast<std::int16_t>(i);
    howl.Process(fresh);
    assert(howl.Active());
    printf("howl fallback ok\n");
}
'''

    def test_process_failure_falls_back_to_passthrough(self):
        """处理失败后明确回退直通，Reset 后可重新启用。"""
        stub_extra = (
            "// 附加替身钩子：让下一次process失败。\n"
            "bool g_fail_next = false;\n"
            "void stub_fail_next_process() { g_fail_next = true; }\n"
        )
        output = self.run_harness(self.FAILURE_HARNESS, stub_extra)
        self.assertIn("howl process failed", output)
        self.assertIn("howl fallback ok", output)

    def test_oversized_input_falls_back_without_corruption(self):
        """超出有界缓冲的输入必须原样返回，后续直通并可重置。"""
        source = r'''
#include <cassert>
#include <cstdint>
#include <vector>
#include "watcher_call_howl.h"
int main() {
    WatcherCallHowlSuppressor howl;
    std::vector<std::int16_t> too_large(1025, 17);
    howl.Process(too_large);
    assert(!howl.Active());
    for (auto x : too_large) assert(x == 17);
    std::vector<std::int16_t> next(320, 21);
    howl.Process(next);
    for (auto x : next) assert(x == 21);
    howl.Reset();
    std::vector<std::int16_t> fresh(320, 9);
    howl.Process(fresh);
    assert(howl.Active());
    for (auto x : fresh) assert(x == 0);
}
'''
        output = self.run_harness(source)
        self.assertIn("howl input exceeds buffer", output)

    def test_off_build_has_inactive_stub(self):
        """正式形态空实现恒不启用，编译不依赖 esp_audio_effects。"""
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            source = temp / "watcher_call_howl_off.cc"
            source.write_text(
                '#include <cassert>\n#include <cstdint>\n#include <vector>\n'
                '#include "watcher_call_howl.h"\n'
                'int main() {\n'
                '    WatcherCallHowlSuppressor howl;\n'
                '    assert(!howl.Active());\n'
                '    std::vector<std::int16_t> pcm(320, 7);\n'
                '    howl.Process(pcm);\n'
                '    for (const auto sample : pcm) assert(sample == 7);\n'
                '    howl.Reset();\n'
                '    assert(!howl.Active());\n'
                '    return 0;\n'
                '}\n'
            )
            binary = temp / "watcher_call_howl_off"
            compile_result = subprocess.run(
                [self.compiler, "-std=gnu++23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "main/signaling"),
                 str(source), "-o", str(binary)],
                check=False, capture_output=True, text=True, timeout=60)
            self.assertEqual(compile_result.returncode, 0,
                             compile_result.stdout + compile_result.stderr)
            subprocess.run([str(binary)], check=True, timeout=30)


class AfePairTraceExportTest(unittest.TestCase):
    """校验输入/输出双流串口记录、块时序及WAV导出。"""

    def make_stream(self, capture_id, session, name, payload, channels, order, block_frames,
                    first_start_us):
        """为一路PCM生成块起止时间、固定宽度时序CRC和分片数据。"""
        frames = len(payload) // (channels * 2)
        timings = []
        start_us = first_start_us
        for block, block_frame_count in enumerate(block_frames):
            end_us = start_us + 4
            timings.append((block, start_us, end_us, block_frame_count))
            start_us = end_us + 6
        timing_data = b"".join(
            struct.pack("<qqI", start, end, block_frame_count)
            for _, start, end, block_frame_count in timings
        )
        timing_crc = zlib.crc32(timing_data) & 0xFFFFFFFF
        pcm_crc = zlib.crc32(payload) & 0xFFFFFFFF
        first_us = timings[0][1] if timings else 0
        last_us = timings[-1][2] if timings else 0
        max_gap_us = 6 if len(timings) > 1 else 0
        lines = [
            f"[AFE_PAIR] BEGIN id={capture_id} session={session} stream={name} "
            f"clock=esp_timer_us rate=16000 channels={channels} format=s16le order={order} "
            f"frames={frames} bytes={len(payload)} crc={pcm_crc:08x} "
            f"timing_crc={timing_crc:08x} blocks={len(timings)} first_us={first_us} "
            f"last_us={last_us} max_gap_us={max_gap_us}"
        ]
        lines.extend(
            f"[AFE_PAIR] TIME id={capture_id} stream={name} block={block} "
            f"start_us={start} end_us={end} frames={block_frame_count}"
            for block, start, end, block_frame_count in timings
        )
        lines.extend(
            f"[AFE_PAIR] DATA id={capture_id} stream={name} offset={offset} "
            f"{payload[offset:offset + 128].hex()}"
            for offset in range(0, len(payload), 128)
        )
        lines.append(
            f"[AFE_PAIR] END id={capture_id} stream={name} "
            f"crc={pcm_crc:08x} timing_crc={timing_crc:08x}"
        )
        return lines

    def make_capture(self, input_payload, output_payload, input_blocks=None, output_blocks=None):
        """构造共享会话ID下的麦克风/参考输入和AFE处理输出。"""
        input_frames = len(input_payload) // 4
        output_frames = len(output_payload) // 2
        input_blocks = input_blocks if input_blocks is not None else ([input_frames] if input_frames else [])
        output_blocks = output_blocks if output_blocks is not None else ([output_frames] if output_frames else [])
        lines = self.make_stream(
            "12345678", 7, "input", input_payload, 2, "mic,reference", input_blocks, 1000
        )
        lines.extend(self.make_stream(
            "12345678", 7, "output", output_payload, 1, "afe-output", output_blocks, 20000
        ))
        return lines

    def test_complete_capture_decodes_both_streams_and_writes_artifacts(self):
        """两路WAV与时序JSON保留各自块数据和共同会话ID。"""
        input_payload = bytes(index & 0xFF for index in range(160 * 4))
        output_payload = bytes((index * 3) & 0xFF for index in range(160 * 2))
        lines = self.make_capture(input_payload, output_payload, [80, 80], [100, 60])
        metadata, payloads = extractor.decode_capture("\nordinary log\n".join(lines))
        self.assertEqual(payloads, {"input": input_payload, "output": output_payload})
        self.assertEqual(metadata["session"], 7)
        self.assertEqual(len(metadata["streams"]["input"]["timings"]), 2)
        self.assertEqual(len(metadata["streams"]["output"]["timings"]), 2)
        self.assertIn("not sample-aligned", metadata["alignment_note"])

        with tempfile.TemporaryDirectory() as directory:
            prefix = Path(directory) / "watcher-a"
            paths = extractor.write_capture_artifacts(prefix, metadata, payloads)
            with wave.open(str(paths[0]), "rb") as wav:
                self.assertEqual((wav.getnchannels(), wav.getframerate()), (2, 16000))
                self.assertEqual(wav.readframes(wav.getnframes()), input_payload)
            with wave.open(str(paths[1]), "rb") as wav:
                self.assertEqual((wav.getnchannels(), wav.getframerate()), (1, 16000))
                self.assertEqual(wav.readframes(wav.getnframes()), output_payload)
            timing = json.loads(paths[2].read_text(encoding="utf-8"))
            self.assertEqual(timing["streams"]["input"]["timings"][1]["frames"], 80)
            self.assertEqual(timing["streams"]["output"]["timings"][0]["start_us"], 20000)

    def test_optional_howl_pair_is_validated_and_exported(self):
        """抑制前后双声道必须完整校验并按原样导出。"""
        input_payload = bytes(range(64))
        output_payload = bytes(range(32))
        howl_payload = bytes((i * 7) & 255 for i in range(64))
        lines = self.make_capture(input_payload, output_payload)
        lines.extend(self.make_stream("12345678", 7, "howl", howl_payload, 2,
                                      "before,after", [8, 8], 30000))
        metadata, payloads = extractor.decode_capture("\n".join(lines))
        self.assertEqual(payloads["howl"], howl_payload)
        with tempfile.TemporaryDirectory() as directory:
            prefix = Path(directory) / "watcher"
            extractor.write_capture_artifacts(prefix, metadata, payloads)
            with wave.open(str(prefix) + "-howl.wav", "rb") as wav:
                self.assertEqual((wav.getnchannels(), wav.getframerate()), (2, 16000))
                self.assertEqual(wav.readframes(wav.getnframes()), howl_payload)
        with self.assertRaises(ValueError):
            extractor.decode_capture("\n".join(lines[:-1]))

    def test_missing_or_corrupted_pcm_and_timing_records_are_rejected(self):
        """缺PCM片段、偏移、时间块或CRC错误均不能通过校验。"""
        input_payload = bytes(index & 0xFF for index in range(160 * 4))
        output_payload = bytes(index & 0xFF for index in range(160 * 2))
        lines = self.make_capture(input_payload, output_payload, [80, 80], [80, 80])
        input_begin = lines.index(next(line for line in lines if "stream=input" in line and "BEGIN" in line))
        input_time = next(i for i, line in enumerate(lines) if "stream=input" in line and "TIME" in line)
        input_data = next(i for i, line in enumerate(lines) if "stream=input" in line and "DATA" in line)
        malformed = [
            lines[:input_data] + lines[input_data + 1:],
            [line.replace("offset=128", "offset=129") if "stream=input" in line and "DATA" in line else line
             for line in lines],
            lines[:input_time] + lines[input_time + 1:],
            [line.replace("start_us=1000", "start_us=1001") if "stream=input" in line and "TIME" in line else line
             for line in lines],
            [line.replace("timing_crc=", "timing_crc=00000000 timing_crc=")
             if i == input_begin else line for i, line in enumerate(lines)],
        ]
        for candidate in malformed:
            with self.subTest(candidate=candidate[:3]), self.assertRaises(ValueError):
                extractor.decode_capture("\n".join(candidate))

    def test_six_second_limit_accepts_a_truncated_final_afe_block(self):
        """96,000输入帧被257帧分块时末块只含139帧，长度和CRC仍须吻合。"""
        input_payload = bytes(range(256)) * (extractor.MAX_INPUT_BYTES // 256)
        block_frames = [257] * 373 + [139]
        lines = self.make_capture(input_payload, b"", block_frames, [])
        metadata, payloads = extractor.decode_capture("\n".join(lines))
        stream = metadata["streams"]["input"]
        self.assertEqual(stream["frames"], extractor.FRAME_CAPACITY)
        self.assertEqual(stream["bytes"], extractor.MAX_INPUT_BYTES)
        self.assertEqual(stream["blocks"], 374)
        self.assertEqual(stream["timings"][-1]["frames"], 139)
        self.assertEqual(payloads["input"], input_payload)
        self.assertEqual(payloads["output"], b"")

        malformed = list(lines)
        time_line = next(i for i, line in enumerate(malformed)
                         if "stream=input" in line and "block=373" in line)
        malformed[time_line] = malformed[time_line].replace("frames=139", "frames=138")
        with self.assertRaisesRegex(ValueError, "总数不一致|时序CRC32"):
            extractor.decode_capture("\n".join(malformed))


class AfePairTraceBuildWiringTest(unittest.TestCase):
    """静态与主机运行检查诊断配置、真实采样点和生命周期同步。"""

    def test_config_is_opt_in_and_constrained_to_watcher_udp_call(self):
        """Kconfig与安全构建入口都要求显式打开Watcher双机通话诊断。"""
        kconfig = (ROOT / "main/Kconfig.projbuild").read_text()
        block = kconfig.split("config UR_AFE_PAIR_TRACE", 1)[1].split("config UR_PLATFORM_BASE_URL", 1)[0]
        self.assertIn("BOARD_TYPE_SEEED_STUDIO_SENSECAP_WATCHER", block)
        self.assertIn("UR_HUMAN_CALL_UDP_AV", block)
        self.assertIn("!UR_SERIAL_WIFI_CONFIG", block)
        self.assertIn("!UR_AI_E2E_TEST", block)
        self.assertIn("default n", block)

        build = (ROOT / "build-watcher.sh").read_text()
        self.assertIn('ENABLE_UR_AFE_PAIR_TRACE="${ENABLE_UR_AFE_PAIR_TRACE:-0}"', build)
        self.assertIn('if [ "$ENABLE_UR_AFE_PAIR_TRACE" = "1" ]; then', build)
        self.assertIn('ENABLE_UR_AFE_PAIR_TRACE="$ENABLE_UR_AFE_PAIR_TRACE"', build)
        self.assertIn('"# CONFIG_UR_AFE_PAIR_TRACE is not set\\n"', build)

    def test_capture_sites_wrap_real_afe_input_and_processed_output(self):
        """输入在feed前，输出来自AFE fetch结果且不进入串口实时打印。"""
        source = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text()
        input_capture = source.index("afe_pair_trace::CopyInput(input_buffer_.data(), chunk_size);")
        input_feed = source.index("afe_iface_->feed(afe_data_, input_buffer_.data());", input_capture)
        self.assertLess(input_capture, input_feed)
        self.assertIn("codec_->input_reference()", source[input_capture - 180:input_capture])
        self.assertIn("codec_->input_channels() == 2", source[input_capture - 180:input_capture])
        output_handler = source.index("void AfeAudioEngine::HandleVoiceResult")
        output_capture = source.index("afe_pair_trace::CopyOutput(result->data", output_handler)
        output_callback = source.index("if (!output_callback_)", output_capture)
        self.assertLess(output_capture, output_callback)

    def test_serial_command_exports_both_streams_and_suppresses_pcm_injection(self):
        """通话后同ID导出双流，诊断构建仍不暴露数字PCM注入命令。"""
        source = (ROOT / "main/boards/sensecap-watcher/sensecap_watcher.cc").read_text()
        self.assertIn('.command = "sig_aec"', source)
        self.assertIn('PrintAfePairTraceStream(id, session, "input"', source)
        self.assertIn('PrintAfePairTraceStream(id, session, "output"', source)
        self.assertIn("AfePairTraceTimingCrc", source)
        self.assertIn("#if CONFIG_UR_AI_SIGNALING_WEBRTC && !CONFIG_UR_AFE_PAIR_TRACE", source)

    def test_howl_experiment_wraps_uplink_before_opus_encode(self):
        """啸叫抑制只挂上行：capture整形后、Opus编码前，且下行不再接入。"""
        source = (ROOT / "main/signaling/ur_signaling_call.cc").read_text()
        encode_fn = source.index("bool EncodeCall(")
        capture_shape = source.index("call_capture_audio_.Process(pcm);", encode_fn)
        howl_call = source.index("call_howl_.Process(pcm);", encode_fn)
        encode_call = source.index("call_codec_->encode(pcm, opus);", encode_fn)
        self.assertLess(capture_shape, howl_call)
        self.assertLess(howl_call, encode_call)
        # 编码函数内只有一次啸叫抑制调用；下行 DecodeCall 不再接入。
        self.assertEqual(source.count("call_howl_.Process"), 1)

        # 下行 DecodeCall 不再包含啸叫抑制。
        decode_fn = source.index("bool DecodeCall(")
        decode_end = source.index("// ReadCapture", decode_fn)
        self.assertNotIn("call_howl_", source[decode_fn:decode_end])

        # 通话开始重建、随腿释放；Kconfig 依赖双流诊断且默认关闭。
        self.assertIn("call_howl_.Reset()", source)
        self.assertIn("WatcherCallHowlSuppressor call_howl_;", source)
        kconfig = (ROOT / "main/Kconfig.projbuild").read_text()
        block = kconfig.split("config UR_HOWL_SUPPRESS_EXP", 1)[1].split(
            "config UR_PLATFORM_BASE_URL", 1)[0]
        self.assertIn("depends on UR_AFE_PAIR_TRACE", block)
        self.assertIn("default n", block)
        self.assertNotIn("下行", block.split("help", 1)[1])

    def test_downlink_gain_caps_at_unity(self):
        """编译真实下行处理，校验默认上限1.0只衰减不放大且极值不溢出。"""
        compiler = shutil.which("g++") or shutil.which("clang++")
        if compiler is None:
            self.skipTest("需要主机C++编译器来执行下行增益边界测试")

        source_dir = ROOT / "main/signaling"
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            stubs = temp / "stubs"
            stubs.mkdir()
            (stubs / "sdkconfig.h").write_text("#pragma once\n")
            harness = temp / "watcher_call_audio_gain.cc"
            harness.write_text(
                r'''#include <algorithm>
#include <cassert>
#include <cmath>
#include <vector>
#include "watcher_call_audio.h"

constexpr double kPi = 3.14159265358979323846;

// FillTone 生成指定频率、幅度的16kHz单声道正弦帧。
static void FillTone(std::vector<std::int16_t>& pcm, int amplitude, int& phase, int freq_hz = 1200) {
    const int period = 16000 / freq_hz;
    for (auto& sample : pcm) {
        sample = static_cast<std::int16_t>(
            std::lrint(amplitude * std::sin(2.0 * kPi * freq_hz * phase / 16000.0)));
        phase = (phase + 1) % period;
    }
}

// FirstFramePeak 处理通话起始首帧并返回峰值；起始包络为0时增益上限直接生效。
static int FirstFramePeak(WatcherCallAudio& audio, int amplitude) {
    int phase = 1;
    std::vector<std::int16_t> pcm(320);
    FillTone(pcm, amplitude, phase);
    audio.Process(pcm);
    int peak = 0;
    for (const auto sample : pcm) {
        peak = std::max(peak, std::abs(static_cast<int>(sample)));
    }
    return peak;
}

// main 校验1.0倍上限：1000幅度输入不得被放大超过高通自身增益的余量。
int main() {
    WatcherCallAudio audio;
    audio.Reset();
    {
        std::vector<std::int16_t> pcm(320, static_cast<std::int16_t>(0));
        audio.Process(pcm);
        for (const auto sample : pcm) assert(sample == 0);
    }

    audio.Reset();
    // 起始包络为0时增益上限直接生效：峰值只反映高通自身增益与允许的少量量化余量。
    const int first_peak = FirstFramePeak(audio, 1000);
    assert(first_peak >= 900);
    assert(first_peak <= 1100);

    audio.Reset();
    // 极值输入不得溢出16位范围。
    const int clipped_peak = FirstFramePeak(audio, 32767);
    assert(clipped_peak <= 32767);
    assert(clipped_peak >= 0);
    return 0;
}
'''
            )
            binary = temp / "watcher_call_audio_gain"
            compile_result = subprocess.run(
                [compiler, "-std=c++17", "-pthread",
                 "-I", str(stubs), "-I", str(source_dir),
                 str(harness), "-o", str(binary)],
                check=False,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(
                compile_result.returncode, 0,
                compile_result.stdout + compile_result.stderr,
            )
            subprocess.run([str(binary)], check=True, timeout=30)

    def test_copy_stop_restart_are_serialized_and_capacity_truncates_both_streams(self):
        """编译真实采集头，压测双路Stop/重启并验证两路末块独立截断。"""
        compiler = shutil.which("g++") or shutil.which("clang++")
        if compiler is None:
            self.skipTest("需要主机C++编译器来执行AFE生命周期并发测试")

        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            stubs = temp / "stubs"
            stubs.mkdir()
            (stubs / "esp_heap_caps.h").write_text(
                "#pragma once\n#include <cstddef>\n#include <cstdlib>\n"
                "#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n"
                "// 测试替身按真实请求长度分配普通主机堆。\n"
                "inline void* heap_caps_malloc(std::size_t size, int) { return std::malloc(size); }\n"
            )
            (stubs / "esp_timer.h").write_text(
                "#pragma once\n#include <atomic>\n#include <cstdint>\n"
                "// 测试替身返回单调递增的块时间。\n"
                "inline int64_t esp_timer_get_time() { static std::atomic<int64_t> now{0}; "
                "return now.fetch_add(1000); }\n"
            )
            harness = temp / "afe_pair_trace_lifecycle.cc"
            harness.write_text(
                r'''#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <thread>
#include <vector>
#include "afe_pair_trace.h"

// main 并发压测采集代次，并核对输入、输出末块截断与同钟时间窗。
int main() {
    using namespace afe_pair_trace;
    std::vector<int16_t> full_input(kFrameCapacity * 2, 0x1111);
    std::vector<int16_t> full_output(kFrameCapacity, 0x2222);
    std::atomic<bool> start_threads{false};

    std::thread copy_task([&] {
        while (!start_threads.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int i = 0; i < 64; ++i) {
            if (!Start()) {
                if (GetState() == State::kRecording) Stop();
                continue;
            }
            CopyInput(full_input.data(), full_input.size());
            CopyOutput(full_output.data(), full_output.size());
            if (GetState() == State::kRecording) Stop();
        }
    });
    std::thread control_task([&] {
        start_threads.store(true, std::memory_order_release);
        for (int i = 0; i < 512; ++i) {
            if (GetState() == State::kRecording) Stop();
            else Start();
            std::this_thread::yield();
        }
    });
    copy_task.join();
    control_task.join();
    if (GetState() == State::kRecording) assert(Stop());
    assert(GetState() == State::kComplete);

    assert(Start());
    constexpr size_t kInputBlockFrames = 257;
    std::vector<int16_t> input_block(kInputBlockFrames * 2);
    size_t input_blocks = 0;
    while (GetState() == State::kRecording) {
        const auto marker = static_cast<int16_t>(input_blocks + 1);
        std::fill(input_block.begin(), input_block.end(), marker);
        CopyInput(input_block.data(), input_block.size());
        ++input_blocks;
    }
    assert(input_blocks == 374);
    assert(input.frames.load() == kFrameCapacity);
    assert(input.blocks.load() == input_blocks);
    assert(input.timings[input_blocks - 1].frames == 139);
    assert(input.samples[(kFrameCapacity - 1) * 2] == 374);
    assert(input.samples[(kFrameCapacity - 1) * 2 + 1] == 374);
    assert(Stop());

    assert(Start());
    constexpr size_t kOutputBlockFrames = 333;
    std::vector<int16_t> output_block(kOutputBlockFrames);
    size_t output_blocks = 0;
    while (GetState() == State::kRecording) {
        const auto marker = static_cast<int16_t>(output_blocks + 1);
        std::fill(output_block.begin(), output_block.end(), marker);
        CopyOutput(output_block.data(), output_block.size());
        ++output_blocks;
    }
    assert(output_blocks == 289);
    assert(output.frames.load() == kFrameCapacity);
    assert(output.blocks.load() == output_blocks);
    assert(output.timings[output_blocks - 1].frames == 96);
    assert(output.samples[kFrameCapacity - 1] == 289);
    assert(Stop());

    assert(Start());
    std::vector<int16_t> next_input(320, 0x2345);
    std::vector<int16_t> next_output(160, 0x3456);
    CopyInput(next_input.data(), next_input.size());
    CopyOutput(next_output.data(), next_output.size());
    assert(Stop());
    assert(input.frames.load() == 160 && output.frames.load() == 160);
    assert(input.timings[0].start_us <= input.timings[0].end_us);
    assert(output.timings[0].start_us <= output.timings[0].end_us);
    assert(input.timings[0].end_us <= output.timings[0].start_us);
    for (size_t i = 0; i < next_input.size(); ++i) assert(input.samples[i] == 0x2345);
    for (size_t i = 0; i < next_output.size(); ++i) assert(output.samples[i] == 0x3456);
    CopyInput(full_input.data(), full_input.size());
    CopyOutput(full_output.data(), full_output.size());
    assert(input.frames.load() == 160 && output.frames.load() == 160);
    assert(GetState() == State::kComplete);

    assert(Start());
    const auto old_generation = generation.load();
    const int16_t before[] = {1, 2, 3};
    const int16_t after[] = {4, 5, 6};
    CopyHowlPair(before, after, 3, old_generation);
    assert(howl.frames.load() == 3 && howl.blocks.load() == 1);
    for (size_t i = 0; i < 3; ++i) {
        assert(howl.samples[i * 2] == before[i]);
        assert(howl.samples[i * 2 + 1] == after[i]);
    }
    assert(Stop());
    assert(Start());
    CopyHowlPair(before, after, 3, old_generation);
    assert(howl.frames.load() == 0);
    CopyHowlPair(before, after, 321, generation.load());
    assert(howl.frames.load() == 0);
    assert(Stop());
}
'''
            )
            binary = temp / "afe_pair_trace_lifecycle"
            source_dir = ROOT / "main/audio/engines"
            compile_result = subprocess.run(
                [compiler, "-std=c++17", "-pthread", "-DCONFIG_UR_HOWL_SUPPRESS_EXP=1",
                 "-I", str(stubs), "-I", str(source_dir), str(harness), "-o", str(binary)],
                check=False,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(compile_result.returncode, 0, compile_result.stdout + compile_result.stderr)
            subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
