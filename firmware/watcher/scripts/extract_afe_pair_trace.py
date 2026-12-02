#!/usr/bin/env python3
"""校验 Watcher AFE 输入/输出双流串口记录，并导出PCM与块时序。"""

import argparse
import json
import re
import struct
import sys
import wave
import zlib
from pathlib import Path
from typing import Optional

FRAME_CAPACITY = 96000
INPUT_CHANNELS = 2
OUTPUT_CHANNELS = 1
MAX_BLOCKS = 2048
MAX_INPUT_BYTES = FRAME_CAPACITY * INPUT_CHANNELS * 2
MAX_OUTPUT_BYTES = FRAME_CAPACITY * OUTPUT_CHANNELS * 2
BEGIN_PATTERN = re.compile(
    r"\[AFE_PAIR\] BEGIN id=(?P<id>[0-9a-f]{8}) session=(?P<session>\d+) "
    r"stream=(?P<stream>input|output|howl) clock=esp_timer_us rate=(?P<rate>\d+) "
    r"channels=(?P<channels>\d+) format=s16le order=(?P<order>[a-z,.-]+) "
    r"frames=(?P<frames>\d+) bytes=(?P<bytes>\d+) crc=(?P<crc>[0-9a-f]{8}) "
    r"timing_crc=(?P<timing_crc>[0-9a-f]{8}) blocks=(?P<blocks>\d+) "
    r"first_us=(?P<first_us>\d+) last_us=(?P<last_us>\d+) "
    r"max_gap_us=(?P<max_gap_us>\d+)"
)
TIME_PATTERN = re.compile(
    r"\[AFE_PAIR\] TIME id=(?P<id>[0-9a-f]{8}) stream=(?P<stream>input|output|howl) "
    r"block=(?P<block>\d+) start_us=(?P<start_us>\d+) end_us=(?P<end_us>\d+) "
    r"frames=(?P<frames>\d+)"
)
DATA_PATTERN = re.compile(
    r"\[AFE_PAIR\] DATA id=(?P<id>[0-9a-f]{8}) stream=(?P<stream>input|output|howl) "
    r"offset=(?P<offset>\d+) (?P<data>[0-9a-f]+)"
)
END_PATTERN = re.compile(
    r"\[AFE_PAIR\] END id=(?P<id>[0-9a-f]{8}) stream=(?P<stream>input|output|howl) "
    r"crc=(?P<crc>[0-9a-f]{8}) timing_crc=(?P<timing_crc>[0-9a-f]{8})"
)


def decode_capture(text: str) -> tuple[dict[str, object], dict[str, bytes]]:
    """校验单会话双流记录，核对PCM和时间窗CRC、长度、块序与单调时序。"""
    capture_id: Optional[str] = None
    session: Optional[int] = None
    current: Optional[dict[str, object]] = None
    streams: dict[str, dict[str, object]] = {}
    payloads: dict[str, bytearray] = {}
    end_crcs: dict[str, tuple[int, int]] = {}
    ended_streams: set[str] = set()

    for line in text.splitlines():
        if "[AFE_PAIR] BEGIN" in line:
            match = BEGIN_PATTERN.search(line)
            if match is None or current is not None:
                raise ValueError("BEGIN记录格式错误或上一数据流尚未结束")
            stream_name = match.group("stream")
            if stream_name in streams:
                raise ValueError(f"数据流重复：{stream_name}")
            if capture_id is None:
                capture_id = match.group("id")
                session = int(match.group("session"))
            elif match.group("id") != capture_id or int(match.group("session")) != session:
                raise ValueError("输入/输出流的ID或采集代次不一致")
            current = {
                "name": stream_name,
                "rate": int(match.group("rate")),
                "channels": int(match.group("channels")),
                "order": match.group("order"),
                "frames": int(match.group("frames")),
                "bytes": int(match.group("bytes")),
                "crc": int(match.group("crc"), 16),
                "timing_crc": int(match.group("timing_crc"), 16),
                "blocks": int(match.group("blocks")),
                "first_us": int(match.group("first_us")),
                "last_us": int(match.group("last_us")),
                "max_gap_us": int(match.group("max_gap_us")),
                "timings": [],
                "data_started": False,
            }
            _validate_stream_header(current)
            streams[stream_name] = current
            payloads[stream_name] = bytearray()
            continue

        if "[AFE_PAIR] TIME" in line:
            match = TIME_PATTERN.search(line)
            if match is None or current is None or current["data_started"]:
                raise ValueError("TIME记录位置错误或格式错误")
            _validate_record_identity(match, capture_id, current)
            timings = current["timings"]
            block_index = len(timings)
            start_us = int(match.group("start_us"))
            end_us = int(match.group("end_us"))
            frames = int(match.group("frames"))
            if int(match.group("block")) != block_index:
                raise ValueError("TIME块序号不连续")
            if frames <= 0 or start_us > end_us:
                raise ValueError("TIME块长度或起止时间无效")
            if timings and start_us < int(timings[-1]["end_us"]):
                raise ValueError("TIME块时钟倒退或重叠")
            timings.append({
                "block": block_index,
                "start_us": start_us,
                "end_us": end_us,
                "frames": frames,
            })
            continue

        if "[AFE_PAIR] DATA" in line:
            match = DATA_PATTERN.search(line)
            if match is None or current is None:
                raise ValueError("DATA记录位置错误或格式错误")
            _validate_record_identity(match, capture_id, current)
            current["data_started"] = True
            payload = payloads[str(current["name"])]
            offset = int(match.group("offset"))
            if offset != len(payload):
                raise ValueError(f"DATA偏移不连续：期望{len(payload)}，实际{offset}")
            try:
                chunk = bytes.fromhex(match.group("data"))
            except ValueError as error:
                raise ValueError("DATA十六进制内容无效") from error
            bytes_per_frame = int(current["channels"]) * 2
            if (not chunk or len(chunk) > 128 or len(chunk) % bytes_per_frame != 0 or
                    len(payload) + len(chunk) > int(current["bytes"])):
                raise ValueError("DATA块长度超出允许范围或未按帧对齐")
            payload.extend(chunk)
            continue

        if "[AFE_PAIR] END" in line:
            match = END_PATTERN.search(line)
            if match is None or current is None:
                raise ValueError("END记录位置错误或格式错误")
            _validate_record_identity(match, capture_id, current)
            stream_name = str(current["name"])
            end_crcs[stream_name] = (
                int(match.group("crc"), 16),
                int(match.group("timing_crc"), 16),
            )
            ended_streams.add(stream_name)
            current = None

    if capture_id is None or session is None or current is not None:
        raise ValueError("串口记录缺少完整双流BEGIN/END")
    if not {"input", "output"}.issubset(streams) or ended_streams != set(streams):
        raise ValueError("输入或AFE输出数据流缺失")

    decoded_payloads: dict[str, bytes] = {}
    for name, metadata in streams.items():
        payload = bytes(payloads[name])
        _validate_stream_payload(metadata, payload, end_crcs[name])
        decoded_payloads[name] = payload

    return {
        "id": capture_id,
        "session": session,
        "clock": "esp_timer_get_time in microseconds",
        "alignment_note": (
            "Each stream timestamp brackets its diagnostic copy window. "
            "Both use the same device clock, but input and AFE output blocks are not sample-aligned; "
            "AFE pipeline delay remains."
        ),
        "streams": streams,
    }, decoded_payloads


def _validate_record_identity(match: re.Match[str], capture_id: Optional[str],
                              current: dict[str, object]) -> None:
    """拒绝跨ID或跨输入/输出流拼接的时序和PCM记录。"""
    if match.group("id") != capture_id or match.group("stream") != current["name"]:
        raise ValueError("记录ID或流名称与BEGIN不一致")


def _validate_stream_header(metadata: dict[str, object]) -> None:
    """核对一路数据流的采样格式、固定容量和空流时间字段。"""
    name = str(metadata["name"])
    expected_channels, expected_order = {
        "input": (2, "mic,reference"), "output": (1, "afe-output"),
        "howl": (2, "before,after"),
    }[name]
    frames = int(metadata["frames"])
    blocks = int(metadata["blocks"])
    maximum_bytes = MAX_OUTPUT_BYTES if name == "output" else MAX_INPUT_BYTES
    if (metadata["rate"] != 16000 or metadata["channels"] != expected_channels or
            metadata["order"] != expected_order):
        raise ValueError(f"{name}流采样格式不匹配")
    if (frames < 0 or frames > FRAME_CAPACITY or
            int(metadata["bytes"]) != frames * expected_channels * 2 or
            int(metadata["bytes"]) > maximum_bytes):
        raise ValueError(f"{name}流长度超出固定上限")
    if blocks < 0 or blocks > MAX_BLOCKS:
        raise ValueError(f"{name}流块数超出固定上限")


def _validate_stream_payload(metadata: dict[str, object], payload: bytes,
                             end_crcs: tuple[int, int]) -> None:
    """检查一路PCM长度、块时间范围、时间CRC及样本CRC。"""
    name = str(metadata["name"])
    timings = metadata["timings"]
    frames = int(metadata["frames"])
    blocks = int(metadata["blocks"])
    if len(timings) != blocks or sum(int(item["frames"]) for item in timings) != frames:
        raise ValueError(f"{name}流块时序计数与样本总数不一致")
    if len(payload) != int(metadata["bytes"]):
        raise ValueError(f"{name}流数据不完整：期望{metadata['bytes']}字节，实际{len(payload)}字节")

    timing_bytes = b"".join(
        struct.pack("<qqI", int(item["start_us"]), int(item["end_us"]), int(item["frames"]))
        for item in timings
    )
    timing_crc = zlib.crc32(timing_bytes) & 0xFFFFFFFF
    if timing_crc != int(metadata["timing_crc"]) or timing_crc != end_crcs[1]:
        raise ValueError(f"{name}流块时序CRC32不一致")
    pcm_crc = zlib.crc32(payload) & 0xFFFFFFFF
    if pcm_crc != int(metadata["crc"]) or pcm_crc != end_crcs[0]:
        raise ValueError(f"{name}流PCM CRC32不一致")

    if not timings:
        if frames != 0 or int(metadata["first_us"]) != 0 or int(metadata["last_us"]) != 0:
            raise ValueError(f"{name}空流声明了样本或时间范围")
        expected_gap = 0
    else:
        if (int(metadata["first_us"]) != int(timings[0]["start_us"]) or
                int(metadata["last_us"]) != int(timings[-1]["end_us"])):
            raise ValueError(f"{name}流首尾时间与块时序不一致")
        expected_gap = max(
            (int(current["start_us"]) - int(previous["end_us"])
             for previous, current in zip(timings, timings[1:])),
            default=0,
        )
    if int(metadata["max_gap_us"]) != expected_gap:
        raise ValueError(f"{name}流最大块间隔与块时序不一致")


def write_wave(path: Path, channels: int, payload: bytes) -> None:
    """将完整性校验通过的PCM原子写为WAV，避免留下半截目标文件。"""
    temporary = path.with_name(path.name + ".tmp")
    try:
        with wave.open(str(temporary), "wb") as output:
            output.setnchannels(channels)
            output.setsampwidth(2)
            output.setframerate(16000)
            output.writeframes(payload)
        temporary.replace(path)
    finally:
        if temporary.exists():
            temporary.unlink()


def write_timing(path: Path, metadata: dict[str, object]) -> None:
    """将同设备时钟下的两路块时序和不作样本对齐承诺的说明原子写入JSON。"""
    temporary = path.with_name(path.name + ".tmp")
    try:
        temporary.write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + "\n",
                             encoding="utf-8")
        temporary.replace(path)
    finally:
        if temporary.exists():
            temporary.unlink()


def write_capture_artifacts(prefix: Path, metadata: dict[str, object],
                            payloads: dict[str, bytes]) -> tuple[Path, Path, Path]:
    """原子写出输入WAV、AFE输出WAV和包含两路块时间窗的JSON。"""
    input_path = Path(str(prefix) + "-input.wav")
    output_path = Path(str(prefix) + "-output.wav")
    timing_path = Path(str(prefix) + "-timing.json")
    streams = metadata["streams"]
    write_wave(input_path, int(streams["input"]["channels"]), payloads["input"])
    write_wave(output_path, int(streams["output"]["channels"]), payloads["output"])
    if "howl" in streams:
        write_wave(Path(str(prefix) + "-howl.wav"), 2, payloads["howl"])
    write_timing(timing_path, metadata)
    return input_path, output_path, timing_path


def main(argv: Optional[list[str]] = None) -> int:
    """校验一份串口双流记录，并生成输入/输出WAV及块时序JSON。"""
    parser = argparse.ArgumentParser(description="校验并提取Watcher AFE输入/输出双流采样")
    parser.add_argument("log", type=Path, help="保存完整sig_aec dump输出的串口日志")
    parser.add_argument("--output-prefix", type=Path, required=True,
                        help="输出文件名前缀，生成-input.wav、-output.wav和-timing.json")
    args = parser.parse_args(argv)

    try:
        metadata, payloads = decode_capture(args.log.read_text(encoding="utf-8", errors="replace"))
        input_metadata = metadata["streams"]["input"]
        output_metadata = metadata["streams"]["output"]
        write_capture_artifacts(args.output_prefix, metadata, payloads)
    except (OSError, ValueError, struct.error) as error:
        print(f"AFE双流导出校验失败：{error}", file=sys.stderr)
        return 1

    print(
        f"已校验会话{metadata['session']}：输入{input_metadata['frames']}帧/"
        f"{input_metadata['blocks']}块，输出{output_metadata['frames']}帧/"
        f"{output_metadata['blocks']}块；输入与处理输出使用同一设备时钟，"
        "时间窗不代表样本点对齐。"
    )
    print(f"输出：{args.output_prefix}-input.wav、-output.wav、-timing.json")
    return 0


if __name__ == "__main__":
    sys.exit(main())
