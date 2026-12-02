"""验证 Watcher 实验单帧采样的取帧与停流并发。"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class WatcherCameraSampleLifecycleTest(unittest.TestCase):
    """使用实际取帧和停流函数，模拟任务退出时的并发通知。"""

    def test_concurrent_frame_and_stop_do_not_notify_stopped_task(self):
        source = (ROOT / 'main/boards/sensecap-watcher/sscma_camera.cc').read_text()
        stop = source[source.index('void SscmaCamera::StopStream() {'):
                      source.index('// StartJpegStream 只能')]
        take = source[source.index('bool SscmaCamera::TakeStreamJPEG('):]
        take = take[:take.index('\n}', take.index('#else')) + 2]
        code = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>
#define CONFIG_UR_CAMERA_SINGLE_SAMPLE_EXP 1
#define portMAX_DELAY 0
#define ESP_LOGI(...)
struct Task { std::atomic<bool> alive{true}; std::atomic<int> stale{0}; };
static void xTaskNotifyGive(Task* task) { if (!task->alive.load()) ++task->stale; }
static void xSemaphoreTake(Task* task, int) { task->alive.store(false); std::this_thread::yield(); }
static void vSemaphoreDelete(Task*) {}
static void sscma_client_break(void*) {}
struct SscmaCamera {
 std::mutex sample_lifecycle_mutex_, sample_command_mutex_, stream_mutex_;
 Task* sample_task_ = nullptr; Task* sample_stopped_ = nullptr;
 std::atomic<bool> sample_stop_{false}, streaming_{true}, jpeg_only_{true};
 std::atomic<uint32_t> stream_seq_{1};
 unsigned char pixel[4]{1,2,3,4};
 struct { unsigned char* buf; } jpeg_data_{pixel};
 size_t stream_jpeg_size_ = 4;
 void* sscma_client_handle_ = this;
 void StopStream();
 bool TakeStreamJPEG(std::vector<uint8_t>& jpeg, uint32_t& sequence);
};
STOP_METHOD
TAKE_METHOD
int main() {
 for (int i=0;i<10000;++i) {
  Task task; SscmaCamera cam; cam.sample_task_=&task; cam.sample_stopped_=&task;
  std::atomic<bool> go{false};
  std::thread reader([&] { while (!go.load()) {} std::vector<uint8_t> jpeg; uint32_t seq=0; cam.TakeStreamJPEG(jpeg,seq); });
  std::thread stop1([&] { while (!go.load()) {} cam.StopStream(); });
  std::thread stop2([&] { while (!go.load()) {} cam.StopStream(); });
  go.store(true); reader.join(); stop1.join(); stop2.join();
  assert(task.stale.load()==0); assert(cam.sample_task_==nullptr); assert(!cam.streaming_.load());
 }
}
'''.replace('STOP_METHOD', stop).replace('TAKE_METHOD', take)
        temp_root = ROOT.parents[1] / '.temp'
        temp_root.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=temp_root, prefix='watcher-camera-lifecycle-') as tmp:
            binary = str(Path(tmp) / 'test')
            built = subprocess.run(
                ['g++', '-std=c++17', '-O2', '-pthread', '-Wall', '-Wextra', '-Werror',
                 '-x', 'c++', '-', '-o', binary], input=code, text=True,
                capture_output=True, timeout=30)
            self.assertEqual(built.returncode, 0, built.stderr)
            run = subprocess.run([binary], text=True, capture_output=True, timeout=45)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
