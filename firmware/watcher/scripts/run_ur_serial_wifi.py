#!/usr/bin/env python3
"""通过 USB 串口为正式固件设置 Wi-Fi：先让设备进入独占换网，再发送候选网络并等待重新上线。

密码只从权限 0600 的文件或标准输入读取，不进入命令行参数、输出或日志文件；固件不回显
输入，串口日志只包含非敏感的阶段信息。设备在 begin 之后和保存之后都会受控重启，USB 串口
可能随之消失再出现，脚本会重新打开端口继续。
"""
from __future__ import annotations

import argparse
import errno
import fcntl
import os
import re
import select
import stat
import struct
import sys
import termios
import time
import zlib
from pathlib import Path

MAGIC = b"URWF"
FRAME_BEGIN = 1
FRAME_CANDIDATE = 2
SSID_MAX = 32
PASSWORD_MAX = 64
NEWLINE = chr(10)

# 固件每个阶段输出的唯一短语；等待时把“成功”与“失败”短语一起匹配，先到者决定结果。
LISTENING = "ur_serial_wifi: serial network change listener ready"
BEGIN_ACCEPTED = "ur_serial_wifi: begin accepted"
BEGIN_REJECTED = "ur_serial_wifi: begin rejected"
EXCLUSIVE = "ur_serial_wifi: exclusive mode: waiting for credentials"
CANDIDATE_ACCEPTED = "ur_serial_wifi: credentials accepted"
CANDIDATE_REJECTED = "ur_serial_wifi: candidate rejected"
CANDIDATE_IGNORED = "ur_serial_wifi: candidate ignored"
GOT_IP = "ur_serial_wifi: station got ip: "
COMMITTED = "ur_serial_wifi: committed"
ROLLING_BACK = "ur_serial_wifi: rolling back"
STORAGE_FAULT = "ur_serial_wifi: storage fault"
DISCONNECTED = "ur_serial_wifi: station disconnected reason="
WIFI_CONNECTED = "Connected to WiFi: "
MQTT_CONNECTED = "UnitedRhino MQTT transport connected"
MQTT_SUBSCRIBED = "UnitedRhino MQTT subscriptions ready"

SEND_ATTEMPTS = 3       # 单帧未获应答时的最多发送次数。
ANSWER_TIMEOUT = 10.0   # 每次发送后等待固件应答的秒数。
VANISH_WINDOW = 3.0     # 重启后观察串口节点是否消失的秒数；保持枚举的设备不会消失。
BOOT_TIMEOUT = 20.0     # 设备重启后等待串口可用的秒数。
ONLINE_TIMEOUT = 90.0   # 保存后等待重新联网并连上平台的秒数。
PANIC_MARKERS = ("Guru Meditation", "Backtrace:", "abort() was called")


def build_frame(frame_type: int, payload: bytes = b"") -> bytes:
    """按固件合同组帧：URWF 魔数、类型、长度、载荷、标准 CRC-32（小端，覆盖类型到载荷）。"""
    if frame_type not in (FRAME_BEGIN, FRAME_CANDIDATE):
        raise ValueError("unsupported frame type")
    if len(payload) > 1 + SSID_MAX + PASSWORD_MAX:
        raise ValueError("payload too long")
    body = bytes([frame_type, len(payload)]) + payload
    return MAGIC + body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def build_candidate(ssid: str, password: str) -> bytes:
    """生成候选帧；名称 1-32 字节、密码 0-64 字节，均不允许 NUL 字节。"""
    name = ssid.encode("utf-8")
    secret = password.encode("utf-8")
    nul = bytes([0])
    if not 1 <= len(name) <= SSID_MAX:
        raise ValueError("Wi-Fi name must be 1-32 bytes")
    if len(secret) > PASSWORD_MAX:
        raise ValueError("Wi-Fi password must be at most 64 bytes")
    if nul in name or nul in secret:
        raise ValueError("Wi-Fi name and password cannot contain NUL")
    return build_frame(FRAME_CANDIDATE, bytes([len(name)]) + name + secret)


def read_password(path: str | None) -> str:
    """从 0600 文件或标准输入读取密码并去掉末尾一个换行；不回显任何内容。"""
    if path is None:
        data = sys.stdin.buffer.read()
    else:
        if stat.S_IMODE(os.stat(path).st_mode) & 0o077:
            raise PermissionError("password file must not be accessible by group or others")
        data = Path(path).read_bytes()
    text = data.decode("utf-8")
    for ending in (chr(13) + NEWLINE, NEWLINE, chr(13)):
        if text.endswith(ending):
            text = text[: -len(ending)]
            break
    if not text:
        raise ValueError("password is empty; this tool only provisions password-protected networks")
    return text


class SerialLog:
    """累积一次连接内的串口日志；按完整行匹配阶段短语，避免分片造成误判。"""

    def __init__(self, sink: Path | None = None):
        self.text = ""
        self._sink = sink

    def feed(self, data: bytes) -> None:
        if not data:
            return
        self.text += data.decode("utf-8", errors="replace")
        if self._sink is not None:
            with self._sink.open("ab") as output:
                output.write(data)

    def seen(self, *phrases: str) -> str | None:
        """返回已出现的第一个短语；设备重启前的最后一行可能没有换行，按结尾匹配兜底。"""
        complete, _, tail = self.text.rpartition(NEWLINE)
        for phrase in phrases:
            if phrase in complete or tail.endswith(phrase):
                return phrase
        return None

    def fault(self) -> str | None:
        for marker in PANIC_MARKERS:
            if marker in self.text:
                return marker
        return None


class SerialPort:
    """独占打开串口并工作在原始模式；关闭时释放排他锁。"""

    def __init__(self, port: str, log: SerialLog):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self._configure()
        except OSError as error:
            os.close(self.fd)
            self.fd = -1
            if error.errno in (errno.EACCES, errno.EAGAIN):
                raise RuntimeError("serial port is used by another program") from error
            raise
        self.log = log

    def _configure(self) -> None:
        attributes = termios.tcgetattr(self.fd)
        attributes[0] = 0
        attributes[1] = 0
        attributes[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attributes[3] = 0
        attributes[4] = termios.B115200
        attributes[5] = termios.B115200
        attributes[6][termios.VMIN] = 0
        attributes[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, attributes)
        # 两条控制线一次置位，避免出现只变化其中一条而触发芯片复位的组合。
        bits = struct.unpack("I", fcntl.ioctl(self.fd, termios.TIOCMGET, struct.pack("I", 0)))[0]
        wanted = bits | termios.TIOCM_DTR | termios.TIOCM_RTS
        fcntl.ioctl(self.fd, termios.TIOCMSET, struct.pack("I", wanted))

    def read(self, timeout: float) -> bytes:
        readable, _, _ = select.select([self.fd], [], [], timeout)
        if not readable:
            return b""
        try:
            return os.read(self.fd, 8192)
        except BlockingIOError:
            return b""

    def write(self, data: bytes) -> None:
        os.write(self.fd, data)

    def close(self) -> None:
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1


def reopen(args: argparse.Namespace, sink: Path | None, wait_boot: bool) -> SerialPort:
    """打开串口并新建日志；设备刚重启时在 BOOT_TIMEOUT 内等节点可用。"""
    if wait_boot:
        # 节点可能先消失再出现：先给它消失的时间，再等到重新出现或超时。
        deadline = time.monotonic() + VANISH_WINDOW
        while os.path.exists(args.port) and time.monotonic() < deadline:
            time.sleep(0.1)
        deadline = time.monotonic() + BOOT_TIMEOUT
        while not os.path.exists(args.port) and time.monotonic() < deadline:
            time.sleep(0.2)
    deadline = time.monotonic() + BOOT_TIMEOUT
    while True:
        try:
            return SerialPort(args.port, SerialLog(sink))
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.3)


def pump(port: SerialPort) -> None:
    port.log.feed(port.read(0.2))


def send_and_wait(port: SerialPort, frame: bytes, *answers: str) -> str | None:
    """发送一帧并等待固件应答；没有应答时按固定间隔重发，仍无应答返回 None。"""
    for _ in range(SEND_ATTEMPTS):
        port.write(frame)
        deadline = time.monotonic() + ANSWER_TIMEOUT
        while time.monotonic() < deadline:
            pump(port)
            found = port.log.seen(*answers)
            if found is not None:
                return found
            fault = port.log.fault()
            if fault is not None:
                raise RuntimeError("device fault: " + fault)
    return None


def wait_for(port: SerialPort, *phrases: str, timeout: float) -> str | None:
    """只读等待任一短语出现，超时返回 None。"""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        pump(port)
        found = port.log.seen(*phrases)
        if found is not None:
            return found
        fault = port.log.fault()
        if fault is not None:
            raise RuntimeError("device fault: " + fault)
    return None


def last_disconnect_reason(text: str) -> str:
    """提取最近一次断开原因码；它是驱动数值，不含名称或凭据。"""
    matches = re.findall(re.escape(DISCONNECTED) + "([0-9-]+)", text)
    return matches[-1] if matches else "none"


def run(args: argparse.Namespace) -> int:
    """执行换网流程并返回退出码；失败时设备按事务自行回滚，脚本不改动设备。"""
    candidate = build_candidate(args.ssid, read_password(args.password_file))
    started = time.monotonic()

    def budget() -> float:
        return max(1.0, args.timeout - (time.monotonic() - started))

    port = reopen(args, args.log, wait_boot=False)
    if not args.candidate_only:
        port.log.feed(port.read(0.5))
        answer = send_and_wait(port, build_frame(FRAME_BEGIN), BEGIN_ACCEPTED, BEGIN_REJECTED)
        if answer == BEGIN_REJECTED:
            print("FAIL begin rejected: firmware lacks serial network change, or an upgrade or change is active")
            return 2
        if answer is None:
            print("FAIL no answer to begin; confirm the firmware enables serial network change")
            return 3
        print("begin accepted; device is restarting into exclusive mode")
        port.close()
        port = reopen(args, args.log, wait_boot=True)
        # 进入独占模式的提示可能早于串口重新打开；等到就继续，等不到也按应答判断。
        wait_for(port, EXCLUSIVE, LISTENING, timeout=8.0)

    answer = send_and_wait(port, candidate, CANDIDATE_ACCEPTED, CANDIDATE_REJECTED, CANDIDATE_IGNORED)
    if answer != CANDIDATE_ACCEPTED:
        detail = answer or "no answer"
        if answer == CANDIDATE_IGNORED:
            detail += " (device is not in exclusive mode; run the full flow)"
        print("FAIL candidate not accepted: " + detail)
        return 5
    print("candidate accepted; waiting for address and commit")
    answer = wait_for(port, COMMITTED, ROLLING_BACK, STORAGE_FAULT, timeout=budget())
    reason = last_disconnect_reason(port.log.text)
    if answer != COMMITTED:
        if answer == STORAGE_FAULT:
            print("FAIL storage fault while saving; networking stopped, restore the backed-up NVS")
            return 8
        state = answer or "timeout"
        print("FAIL network not saved (" + state + "); last disconnect reason " + reason)
        return 7
    address_match = re.search(re.escape(GOT_IP) + "([0-9.]+)", port.log.text)
    address = address_match.group(1) if address_match else "unknown"
    print("committed with address " + address + "; device is restarting into normal mode")
    port.close()
    port = reopen(args, args.log, wait_boot=True)
    answer = wait_for(port, MQTT_SUBSCRIBED, timeout=min(ONLINE_TIMEOUT, budget()))
    online = answer == MQTT_SUBSCRIBED and WIFI_CONNECTED in port.log.text and MQTT_CONNECTED in port.log.text
    if not online:
        print("FAIL device did not come back online after commit: " + (answer or "timeout"))
        return 6
    port.close()
    print("PASS ssid=" + args.ssid + " ip=" + address + " mqtt=connected")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", required=True,
                        help="设备串口；建议使用 /dev/serial/by-id 下的稳定路径")
    parser.add_argument("--ssid", required=True, help="要写入设备的 Wi-Fi 名称")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--password-file", help="权限 0600 的密码文件")
    source.add_argument("--password-stdin", action="store_true", help="从标准输入读取密码")
    parser.add_argument("--candidate-only", action="store_true",
                        help="设备已在独占换网等待时只发送候选网络")
    parser.add_argument("--timeout", type=float, default=240.0,
                        help="从进入流程到保存完成的总时限（秒），默认 240")
    parser.add_argument("--log", type=Path, help="把串口日志追加到该文件；固件不输出密码")
    args = parser.parse_args(argv)
    os.umask(0o077)
    try:
        return run(args)
    except (OSError, ValueError, RuntimeError) as error:
        # 这几类错误的消息只含固定文案或路径，不含密码。
        print("FAIL " + type(error).__name__ + ": " + str(error))
        return 1


if __name__ == "__main__":
    sys.exit(main())
