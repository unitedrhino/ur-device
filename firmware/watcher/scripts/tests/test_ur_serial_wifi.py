"""编译真实串口换网帧解析器，验证分片、噪声、校验，并与主机脚本的组帧函数对拍。"""
import os
import random
import stat
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))

import run_ur_serial_wifi as host  # noqa: E402


class SerialWifiFrameTest(unittest.TestCase):
    """主机用例只验证帧合同与脚本输入边界；真实串口、驱动与设备回滚仍须实机验收。"""

    def compile(self, directory, *flags):
        compiler = os.environ.get("CXX") or "g++"
        binary = str(Path(directory) / "serial-frame-test")
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        f"-I{ROOT / 'main/unitedrhino'}",
                        str(ROOT / "scripts/tests/cpp/ur_serial_frame_test.cc"),
                        "-o", binary, *flags], check=True, capture_output=True, text=True)
        return binary

    def test_parser_contract_ten_times(self):
        """整帧、逐字节分片、噪声对齐、校验失败丢弃与凭据边界重复十次。"""
        with tempfile.TemporaryDirectory() as directory:
            binary = self.compile(directory)
            for _ in range(10):
                subprocess.run([binary], check=True, capture_output=True)

    def test_host_frames_decode_in_firmware_parser(self):
        """脚本组出的帧流经随机分片与噪声后仍被固件解析器还原为同一组凭据。"""
        generator = random.Random(20261124)
        alphabet = "abcdefghijklmnopqrstuvwxyz0123456789-_"
        pairs = [("LYAiYL", "p" + "".join(generator.choice(alphabet) for _ in range(11))),
                 ("U" * 32, "URWF" + "".join(generator.choice(alphabet) for _ in range(60))),
                 ("net", "x")]
        noise = bytes(generator.randrange(256) for _ in range(400)) + b"URWF\x02\x00URWU"
        stream = (noise + host.build_frame(host.FRAME_BEGIN) + host.build_candidate(*pairs[0])
                  + noise[:37] + host.build_candidate(*pairs[1])
                  + host.build_frame(host.FRAME_BEGIN) + host.build_candidate(*pairs[2]))
        self.assertGreater(len(stream), 64)
        expected = ["B", "C " + pairs[0][0].encode().hex() + " " + pairs[0][1].encode().hex(),
                    "C " + pairs[1][0].encode().hex() + " " + pairs[1][1].encode().hex(),
                    "B", "C " + pairs[2][0].encode().hex() + " " + pairs[2][1].encode().hex(),
                    "END"]
        with tempfile.TemporaryDirectory() as directory:
            binary = self.compile(directory)
            result = subprocess.run([binary, "--interop"], input=stream, check=True,
                                    capture_output=True)
        self.assertEqual(result.stdout.decode().splitlines(), expected)

    def test_candidate_frame_bounds(self):
        """名称与密码的长度边界、NUL 拒绝以及 CRC 与标准库一致。"""
        largest = host.build_candidate("n" * 32, "p" * 64)
        self.assertEqual(len(largest), 4 + 1 + 1 + 97 + 4)
        self.assertEqual(largest[:6], b"URWF" + bytes([2, 97]))
        self.assertEqual(int.from_bytes(largest[-4:], "little"), zlib.crc32(largest[4:-4]))
        host.build_candidate("n", "")
        for ssid, password in (("", "p"), ("n" * 33, "p"), ("n", "p" * 65), ("n" + chr(0), "p"),
                               ("n", "p" + chr(0))):
            with self.assertRaises(ValueError):
                host.build_candidate(ssid, password)
        with self.assertRaises(ValueError):
            host.build_frame(3)

    def test_password_file_and_log_rules(self):
        """过宽权限的密码文件被拒绝，末尾换行被去掉；日志短语按完整行或结尾匹配。"""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "wifi.pass"
            path.write_text("secret" + chr(10))
            path.chmod(0o600)
            self.assertEqual(host.read_password(str(path)), "secret")
            path.chmod(0o640)
            with self.assertRaises(PermissionError):
                host.read_password(str(path))
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o640)
            path.write_text("")
            path.chmod(0o600)
            with self.assertRaises(ValueError):
                host.read_password(str(path))
        log = host.SerialLog()
        log.feed(b"I (1) ur_serial_wifi: begin acc")
        self.assertIsNone(log.seen(host.BEGIN_ACCEPTED, host.BEGIN_REJECTED))
        log.feed(b"epted request=ab\r\n")
        self.assertEqual(log.seen(host.BEGIN_REJECTED, host.BEGIN_ACCEPTED), host.BEGIN_ACCEPTED)
        log.feed(b"I (2) ur_serial_wifi: committed")
        self.assertEqual(log.seen(host.COMMITTED), host.COMMITTED)


if __name__ == "__main__":
    unittest.main()
