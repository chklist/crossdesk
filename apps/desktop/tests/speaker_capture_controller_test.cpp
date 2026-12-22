#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "speaker_capture_controller.h"

namespace {
using namespace std::chrono_literals;
using crossdesk::SpeakerCapturer;
using crossdesk::SpeakerCaptureController;
using Callback = SpeakerCapturer::speaker_data_cb;
using Bytes = std::vector<unsigned char>;
constexpr size_t kFrame = 480 * 2;

void Expect(bool ok, const char* message) {
  if (!ok) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

struct Recorder {
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<Callback> inputs;
  std::vector<Bytes> output;
  size_t destroyed = 0;
  bool muted = false, all_outputs = false, fail = false;
  bool hold_delivery = false;

  Callback Input(size_t attempt, bool mute = false, bool all = false) {
    std::unique_lock lock(mutex);
    Expect(changed.wait_for(lock, 3s, [&] { return inputs.size() >= attempt; }),
           "capture did not start");
    Expect(inputs.size() == attempt && muted == mute && all_outputs == all,
           "unexpected capture scope or extra restart");
    return inputs.back();
  }

  void WaitDestroyed(size_t count) {
    std::unique_lock lock(mutex);
    Expect(changed.wait_for(lock, 3s, [&] { return destroyed >= count; }),
           "native capture did not stop");
  }

  void ExpectFrames(const std::vector<Bytes>& expected) {
    std::unique_lock lock(mutex);
    Expect(changed.wait_for(lock, 3s, [&] { return output.size() >= expected.size(); }),
           "missing audio frame");
    Expect(output == expected, "incorrect samples, ordering, or stale callback");
  }
};

class FakeSpeaker final : public SpeakerCapturer {
 public:
  explicit FakeSpeaker(std::shared_ptr<Recorder> recorder) : recorder_(std::move(recorder)) {}
  int Init(speaker_data_cb callback) override {
    std::lock_guard lock(recorder_->mutex);
    recorder_->inputs.push_back(std::move(callback));
    recorder_->muted = mute_local_output_;
    recorder_->all_outputs = capture_all_outputs_;
    recorder_->changed.notify_all();
    return 0;
  }
  int Start() override {
    std::lock_guard lock(recorder_->mutex);
    return recorder_->fail ? -1 : 0;
  }
  int Stop() override { return 0; }
  bool IsRunning() const override { return true; }
  int Destroy() override {
    std::lock_guard lock(recorder_->mutex);
    ++recorder_->destroyed;
    recorder_->changed.notify_all();
    return 0;
  }

 private:
  std::shared_ptr<Recorder> recorder_;
};

void Feed(const Callback& input, Bytes bytes) {
  input(bytes.data(), bytes.size(), "native");
}
}  // namespace

int main() {
  auto recorder = std::make_shared<Recorder>();
  auto demand = std::make_shared<std::atomic<bool>>(true);
  const auto needed = [demand] { return demand->load(); };
  SpeakerCaptureController controller(
      [recorder] { return std::make_unique<FakeSpeaker>(recorder); },
      [recorder](unsigned char* data, size_t size, const char* stream) {
        Expect(size == kFrame && std::string(stream) == "audio", "invalid PCM frame");
        std::unique_lock lock(recorder->mutex);
        recorder->output.emplace_back(data, data + size);
        recorder->changed.notify_all();
        Expect(recorder->changed.wait_for(lock, 3s, [&] { return !recorder->hold_delivery; }),
               "idle cancellation blocked on an in-flight frame");
      },
      {1, 5ms, 5ms});

  controller.SetEnabled(true, needed);
  const auto first = recorder->Input(1);
  first(nullptr, kFrame, "native");
  Feed(first, Bytes(3, 7));
  Feed(first, Bytes(320, 1));
  Feed(first, Bytes(640, 2));
  Bytes split(320, 1);
  split.resize(kFrame, 2);
  std::vector<Bytes> expected{split};
  recorder->ExpectFrames(expected);

  // A single stalled callback must keep only the latest 80 ms, in order.
  Bytes burst;
  for (unsigned char i = 0; i < 10; ++i) {
    burst.insert(burst.end(), kFrame, i);
    if (i >= 2) expected.emplace_back(kFrame, i);
  }
  Feed(first, std::move(burst));
  recorder->ExpectFrames(expected);

  Feed(first, Bytes(100, 4));
  controller.SetEnabled(false);
  controller.SetEnabled(true, needed);
  const auto second = recorder->Input(2);
  Feed(first, Bytes(kFrame, 99));
  Feed(second, Bytes(kFrame, 0));
  expected.emplace_back(kFrame, 0);
  recorder->ExpectFrames(expected);

  controller.SetOptions({true, true});
  const auto third = recorder->Input(3, true, true);
  Feed(second, Bytes(kFrame, 99));
  Feed(third, Bytes(kFrame, 5));
  expected.emplace_back(kFrame, 5);
  recorder->ExpectFrames(expected);
  *demand = false;  // No more frames, the worker must still notice.
  recorder->WaitDestroyed(3);
  Expect(!controller.IsRunning(), "a disconnected silent device remained active");

  *demand = true;
  {
    std::lock_guard lock(recorder->mutex);
    recorder->fail = true;
  }
  controller.SetEnabled(true, needed);
  const auto failed = recorder->Input(4, true, true);
  recorder->WaitDestroyed(4);
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!controller.TakeMuteFailure()) {
    Expect(std::chrono::steady_clock::now() < deadline, "missing mute failure");
    std::this_thread::sleep_for(1ms);
  }
  Expect(!controller.TakeMuteFailure(), "mute failure should be reported once");
  {
    std::lock_guard lock(recorder->mutex);
    recorder->fail = false;
  }
  controller.SetOptions({true, false});
  const auto fifth = recorder->Input(5, true, false);
  {
    std::lock_guard lock(recorder->mutex);
    recorder->hold_delivery = true;
  }
  Feed(failed, Bytes(kFrame, 99));
  Feed(fifth, Bytes(kFrame, 6));
  expected.emplace_back(kFrame, 6);
  recorder->ExpectFrames(expected);
  controller.StopIfIdle();
  Expect(controller.IsRunning(), "a replacement controller still needs audio");
  Feed(fifth, Bytes(kFrame, 99));
  *demand = false;
  controller.StopIfIdle();
  Expect(!controller.IsRunning(), "idle cancellation must not wait for delivery");
  *demand = true;
  controller.SetEnabled(true, needed);
  {
    std::lock_guard lock(recorder->mutex);
    recorder->hold_delivery = false;
    recorder->changed.notify_all();
  }
  const auto last = recorder->Input(6, true, false);
  Feed(last, Bytes(kFrame, 7));
  expected.emplace_back(kFrame, 7);
  recorder->ExpectFrames(expected);
  controller.Shutdown();
  Feed(last, Bytes(kFrame, 99));
  controller.SetEnabled(true, needed);
  Expect(!controller.IsRunning(), "shutdown must be terminal");
  std::lock_guard lock(recorder->mutex);
  Expect(recorder->destroyed == 6 && recorder->inputs.size() == 6 && recorder->output == expected,
         "muted capture must be restored before shutdown returns");
}
