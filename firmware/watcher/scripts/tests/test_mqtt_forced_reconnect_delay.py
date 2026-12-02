"""回放真实主动重连分支及重试尾段，防止自愈重建误等网络故障退避。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def block(source, signature):
    """提取完整花括号块，保留生产分支的控制流。"""
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class ForcedReconnectDelayTest(unittest.TestCase):
    """用虚拟时钟检查主动重建及时执行、真正失败仍退避且不误清身份。"""

    def test_forced_reconnect_skips_failure_backoff(self):
        source = (ROOT / 'main/unitedrhino/ur_device.c').read_text()
        loop = block(source, 'static void ur_device_task(')
        declarations = loop[loop.index('int final_error ='):loop.index('        while (true) {',
                                                                     loop.index('int final_error ='))]
        force = block(loop, 'if (s_force_mqtt_reconnect)')
        start = loop.index('        ur_destroy_mqtt_client();\n        auth_failures =')
        tail = loop[start:loop.rindex('\n    }')]
        code = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(value) (value)
enum { UNITEDRHINO_RET_SUCCESS=0, UNITEDRHINO_ERR_MQTT_ATTEMPTING_RECONNECT=-5,
       UR_AUTH_FAILURE_LIMIT=3, UR_NETWORK_ERROR_AUTH=1, UR_NETWORK_ROLLBACK=2 };
static bool s_force_mqtt_reconnect=false, s_connected=true;
static int destroyed=0, delays=0, elapsed=0, cleared=0, attempts=0;
void ur_network_disconnected() {}
void ur_destroy_mqtt_client() { ++destroyed; }
bool ur_is_auth_error(int) { return false; }
bool ur_network_protect_credentials() { return false; }
int ur_network_fail(int) { return 0; }
void esp_restart() { assert(false); }
void ur_bridge_clear_device_secret() { ++cleared; }
uint32_t ur_next_retry_delay(size_t* index) { ++*index; return 30000; }
void vTaskDelay(int duration) { ++delays; elapsed+=duration; }
// 两个片段之间保留生产清理点；硬件调用替为计数器，不复制重试策略。
void iteration(bool forced) {
    s_force_mqtt_reconnect=forced; s_connected=true;
    size_t retry_index=0; int auth_failures=0; attempts=0;
    while (true) {
        if (++attempts==2) return;
        DECLARATIONS
        do {
            FORCE
            final_error=-99;
        } while(false);
        TAIL
    }
}
int main() {
    iteration(true);
    assert(attempts==2 && !s_force_mqtt_reconnect && !s_connected);
    assert(elapsed==0 && delays==0);
    assert(destroyed==1 && cleared==0);
    destroyed=delays=elapsed=0;
    iteration(false);
    assert(attempts==2 && elapsed==30000 && delays==1);
    assert(destroyed==1 && cleared==0);
}
'''.replace('DECLARATIONS', declarations).replace('FORCE', force).replace('TAIL', tail)
        with tempfile.TemporaryDirectory(prefix='watcher-forced-reconnect-') as directory:
            binary = str(Path(directory) / 'forced-reconnect')
            built = subprocess.run(['g++', '-std=c++17', '-x', 'c++', '-', '-o', binary],
                                   input=code, text=True, capture_output=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([binary], text=True, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_repeated_auth_failures_preserve_watcher_secret(self):
        """回放连接失败和运行期断链两条真实分支，检查密钥保护及退避。"""
        source = (ROOT / 'main/unitedrhino/ur_device.c').read_text()
        loop = block(source, 'static void ur_device_task(')
        start = loop.index('            if (auth_failures >= UR_AUTH_FAILURE_LIMIT) {')
        end = loop.index('            vTaskDelay(pdMS_TO_TICKS(delay));', start)
        first = loop[start:end + len('            vTaskDelay(pdMS_TO_TICKS(delay));')]
        start = loop.index('        if (auth_failures >= UR_AUTH_FAILURE_LIMIT) {', end)
        end = loop.index('        vTaskDelay(pdMS_TO_TICKS(delay));', start)
        second = loop[start:end + len('        vTaskDelay(pdMS_TO_TICKS(delay));')]
        code = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define pdMS_TO_TICKS(x) (x)
enum { UR_AUTH_FAILURE_LIMIT=3 };
int cleared=0, delayed=0;
bool ur_bridge_clear_device_secret(){++cleared;return true;}
uint32_t ur_next_retry_delay(size_t* index){++*index;return 30000;}
void vTaskDelay(int ms){delayed+=ms;}
void check(bool initial, bool forced){
 int auth_failures=3; size_t retry_index=2; bool reconnect_requested=forced;
 cleared=delayed=0;
 do {
  if(initial) {
FIRST
  } else {
SECOND
  }
 } while(false);
 assert(auth_failures==0);
#if CONFIG_BOARD_TYPE_SEEED_STUDIO_SENSECAP_WATCHER
 assert(cleared==0 && delayed==30000 && retry_index==3);
#else
 assert(cleared==1 && delayed==0 && retry_index==0);
#endif
}
int main(){check(true,false);check(false,false);check(false,true);}
'''.replace('FIRST', first).replace('SECOND', second)
        with tempfile.TemporaryDirectory(prefix='watcher-auth-retain-') as directory:
            for watcher in (0, 1):
                binary = str(Path(directory) / f'auth-retain-{watcher}')
                built = subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                                        f'-DCONFIG_BOARD_TYPE_SEEED_STUDIO_SENSECAP_WATCHER={watcher}',
                                        '-x', 'c++', '-', '-o', binary], input=code, text=True,
                                       capture_output=True, timeout=30)
                self.assertEqual(built.returncode, 0, built.stderr)
                result = subprocess.run([binary], text=True, capture_output=True, timeout=5)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
