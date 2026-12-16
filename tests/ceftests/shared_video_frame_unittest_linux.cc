// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "tests/shared/browser/video_pattern_linux.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <limits>
#include <set>
#include <string>

#include "include/cef_command_line.h"
#include "include/cef_task_manager.h"
#include "include/wrapper/cef_closure_task.h"
#include "tests/ceftests/routing_test_handler.h"
#include "tests/ceftests/test_util.h"
#include "tests/ceftests/video_test_fence_linux.h"
#include "tests/gtest/include/gtest/gtest.h"
#include "tests/shared/renderer/client_app_renderer.h"

namespace {

constexpr char kURL[] = "https://tests-video-frame.test/pattern";
constexpr char kChild[] = "https://tests-video-frame.test/child";
constexpr char kNext[] = "https://tests-video-frame.test/next";

class VideoDelegate final : public client::ClientAppRenderer::Delegate {
 public:
  bool OnSharedVideoFrame(CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefV8Context> context,
                          uint64_t stream_id,
                          uint64_t frame_id,
                          CefRefPtr<CefV8Value> value) override {
    if (frame->GetURL() != kURL && frame->GetURL() != kChild &&
        frame->GetURL() != "https://tests-video-frame.test/pushed#fragment") {
      return false;
    }
    auto receive = context->GetGlobal()->GetValue("receive");
    if (!receive || !receive->IsFunction()) {
      return false;
    }
    auto result = receive->ExecuteFunction(
        nullptr, {value, CefV8Value::CreateString(std::to_string(stream_id)),
                  CefV8Value::CreateString(std::to_string(frame_id))});
    return result && result->IsBool() && result->GetBoolValue();
  }

 private:
  IMPLEMENT_REFCOUNTING(VideoDelegate);
};

enum class Mode {
  kInvalid,
  kCanvas,
  kClones,
  kUnhandled,
  kNavigate,
  kReload,
  kLoss,
  kGpuLoss,
  kFence,
  kNavigateBeforeAcquire
};

// Count only references to this allocation. Unrelated browser activity
// changes the total number of open descriptors during a test.
int CountReferences(const struct stat& buffer) {
  DIR* dir = opendir("/proc/self/fd");
  if (!dir) {
    return -1;
  }
  int count = 0;
  while (auto* entry = readdir(dir)) {
    struct stat st;
    if (fstatat(dirfd(dir), entry->d_name, &st, 0) == 0 &&
        st.st_dev == buffer.st_dev && st.st_ino == buffer.st_ino) {
      ++count;
    }
  }
  closedir(dir);
  return count;
}

class VideoTest final : public RoutingTestHandler,
                        public CefSharedVideoFrameCallback {
 public:
  explicit VideoTest(Mode mode, video_test::TestFence* fence)
      : mode_(mode), fence_(fence) {}

  void RunTest() override {
    std::string html = R"HTML(
      <canvas width="256" height="128"></canvas>
      <script>
      const copies = [];
      function send(request) { testQuery({request}); }
      function receive(frame, streamId, frameId) {
        if (!(frame instanceof VideoFrame) || frame.timestamp !== 1234567 ||
            frame.codedWidth !== 128 || frame.codedHeight !== 64 ||
            frame.displayWidth !== 128 || frame.displayHeight !== 64) {
          send('bad metadata');
          return false;
        }
        if (streamId === '1' && frameId === '1') {
          copies.push(frame);
          send('signal');
          return true;
        }
        if (streamId !== '0' ||
            frameId !== (gated && copies.length === 2 ? '2' : '0')) {
          send('bad identifiers or delivery order');
          return false;
        }
        if (decline) {
          setTimeout(() => send(frame.codedWidth === 0 ? 'closed' : 'open'), 0);
          return false;
        }
        copies.push(frame.clone());
        frame.close();
        const c = document.querySelector('canvas').getContext('2d');
        performance.mark('SharedVideoFrame.draw.start');
        c.drawImage(copies.at(-1), 0, 0, c.canvas.width, c.canvas.height);
        performance.mark('SharedVideoFrame.draw.end');
        if (traceOnly) {
          requestAnimationFrame(() => requestAnimationFrame(() => send('held')));
          return true;
        }
        const colors = [[255,0,0], [0,255,0], [0,0,255], [255,255,255]];
        const ok = colors.every((rgb, i) => {
          const pixel = c.getImageData(i % 2 ? 192 : 64, i < 2 ? 32 : 96, 1, 1).data;
          return pixel[3] === 255 && rgb.every((v, j) => Math.abs(v - pixel[j]) <= 2);
        });
        send(ok ? 'held' : 'bad pixels');
        return true;
      }
      </script>)HTML";
    html +=
        std::string("<script>const decline = ") +
        (mode_ == Mode::kUnhandled ? "true" : "false") +
        "; const gated = " + (mode_ == Mode::kFence ? "true" : "false") +
        "; const traceOnly = " + (mode_ == Mode::kCanvas ? "true" : "false") +
        "; send('ready');</script>";
    AddResource(kURL, html, "text/html");
    AddResource(kNext, "<script>testQuery({request:'next'});</script>",
                "text/html");
    CreateBrowser(kURL);
    SetTestTimeout(20000);
  }

  bool OnQuery(CefRefPtr<CefBrowser> browser,
               CefRefPtr<CefFrame> frame,
               int64_t query_id,
               const CefString& request,
               bool persistent,
               CefRefPtr<Callback> callback) override {
    callback->Success("");
    if (request == "ready") {
      if (mode_ == Mode::kReload && stream_) {
        EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_DOCUMENT_LOST,
                  stream_->SendFrame(CefSharedVideoFrameDescriptor(), this));
        EXPECT_TRUE(
            frame->CreateSharedVideoStream(CefSharedVideoStreamSettings()));
        observed_ = true;
        MaybeDone();
      } else {
        Start(frame);
      }
    } else if (request == "held") {
      EXPECT_EQ(kURL, frame->GetURL().ToString());
      EXPECT_EQ(0, completed_);
      if (++held_ == (mode_ == Mode::kFence ? 2 : expected_)) {
        if (mode_ == Mode::kNavigate) {
          frame->LoadURL(kNext);
        } else if (mode_ == Mode::kReload) {
          browser->Reload();
        } else if (mode_ == Mode::kGpuLoss) {
          auto tasks = CefTaskManager::GetTaskManager();
          CefTaskManager::TaskIdList ids;
          bool killed = false;
          if (tasks && tasks->GetTaskIdsList(ids)) {
            for (auto id : ids) {
              CefTaskInfo info;
              if (tasks->GetTaskInfo(id, info) &&
                  info.type == CEF_TASK_TYPE_GPU && info.is_killable) {
                killed = tasks->KillTask(id);
                break;
              }
            }
          }
          if (!killed) {
            ADD_FAILURE() << "Could not terminate the test GPU process";
            DestroyTest();
          }
        } else if (mode_ == Mode::kLoss) {
          auto tasks = CefTaskManager::GetTaskManager();
          auto task = tasks->GetTaskIdForBrowserId(browser->GetIdentifier());
          EXPECT_GE(task, 0);
          EXPECT_TRUE(task >= 0 && tasks->KillTask(task));
        } else {
          EXPECT_TRUE(mode_ == Mode::kClones || mode_ == Mode::kFence ||
                      mode_ == Mode::kCanvas);
          EXPECT_TRUE(mode_ != Mode::kFence || signaled_);
          // Leave the clones open across a renderer round trip.
          frame->ExecuteJavaScript("send('release')", kURL, 0);
        }
      }
    } else if (request == "release") {
      EXPECT_EQ(0, completed_);
      releasing_ = true;
      frame->ExecuteJavaScript("copies.forEach(f => f.close())", kURL, 0);
    } else if (request == "closed" || request == "next") {
      EXPECT_EQ(request == "next" ? kNext : kURL, frame->GetURL().ToString());
      if (request == "next") {
        EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_DOCUMENT_LOST,
                  stream_->SendFrame(CefSharedVideoFrameDescriptor(), this));
        EXPECT_TRUE(
            frame->CreateSharedVideoStream(CefSharedVideoStreamSettings()));
      }
      if (mode_ == Mode::kNavigateBeforeAcquire) {
        EXPECT_EQ(0, held_);
        EXPECT_TRUE(fence_->Signal());
      }
      observed_ = true;
      MaybeDone();
    } else if (request == "signal") {
      EXPECT_EQ(0, held_);
      EXPECT_EQ(0, completed_);
      signaled_ = fence_ && fence_->Signal();
      EXPECT_TRUE(signaled_);
    } else {
      ADD_FAILURE() << request.ToString();
      DestroyTest();
    }
    return true;
  }

  void OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser,
                                 TerminationStatus status,
                                 int code,
                                 const CefString& error) override {
    RoutingTestHandler::OnRenderProcessTerminated(browser, status, code, error);
    EXPECT_EQ(Mode::kLoss, mode_);
    EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_DOCUMENT_LOST,
              stream_->SendFrame(CefSharedVideoFrameDescriptor(), this));
    observed_ = true;
    MaybeDone();
  }

  void OnComplete(cef_shared_video_frame_status_t status, bool safe) override {
    EXPECT_TRUE(CefCurrentlyOn(TID_UI));
    EXPECT_FALSE(submitting_);
    EXPECT_LE(++completed_, expected_);
    if (mode_ == Mode::kGpuLoss) {
      EXPECT_EQ(CEF_SHARED_VIDEO_FAILED, status);
      EXPECT_FALSE(safe);
      return MaybeDone();
    }
    if (mode_ == Mode::kNavigate || mode_ == Mode::kNavigateBeforeAcquire ||
        mode_ == Mode::kReload || mode_ == Mode::kLoss) {
      EXPECT_EQ(CEF_SHARED_VIDEO_DOCUMENT_LOST, status);
      EXPECT_FALSE(safe);
    } else {
      EXPECT_EQ(mode_ == Mode::kUnhandled ? CEF_SHARED_VIDEO_UNHANDLED
                                          : CEF_SHARED_VIDEO_HANDLED,
                status);
      EXPECT_TRUE(safe);
      if (mode_ != Mode::kUnhandled) {
        EXPECT_TRUE(releasing_);
        EXPECT_EQ(mode_ == Mode::kFence ? 2 : expected_, held_);
      }
    }
    if (status == CEF_SHARED_VIDEO_IMPORT_FAILED ||
        status == CEF_SHARED_VIDEO_FAILED) {
      ADD_FAILURE() << "SharedImage import or GPU synchronization unavailable";
      DestroyTest();
      return;
    }
    MaybeDone();
  }

 private:
  void Start(CefRefPtr<CefFrame> frame) {
    submitting_ = true;
    CefSharedVideoStreamSettings settings;
    EXPECT_EQ(8u, settings.max_pending_frames);
    if (mode_ == Mode::kClones) {
      settings.max_pending_frames = 3;
    }
    stream_ = frame->CreateSharedVideoStream(settings);
    ASSERT_TRUE(stream_);
    if (mode_ == Mode::kInvalid) {
      EXPECT_FALSE(frame->CreateSharedVideoStream(settings));
      settings.stream_id = 1;
      settings.max_pending_frames = 0;
      EXPECT_FALSE(frame->CreateSharedVideoStream(settings));
      CefSharedVideoFrameDescriptor d;
      d.width = d.height = 1;
      d.stride = d.allocation_size = 4;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(d, this));
      d.dma_buf_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
      ASSERT_GE(d.dma_buf_fd, 0);
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(d, this));
      EXPECT_NE(-1, fcntl(d.dma_buf_fd, F_GETFD));
      close(d.dma_buf_fd);
      if (CefCommandLine::GetGlobalCommandLine()->HasSwitch("disable-gpu")) {
        auto pattern = client::VideoPattern::Create();
        ASSERT_TRUE(pattern);
        EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_GPU_UNAVAILABLE,
                  stream_->SendFrame(pattern->descriptor(), this));
      }
      DestroyTest();
      return;
    }
    auto pattern = client::VideoPattern::Create();
    if (!pattern) {
      ADD_FAILURE() << "EGL/GBM BGRA8 producer unavailable";
      DestroyTest();
      return;
    }
    auto d = pattern->descriptor();
    ASSERT_EQ(0, fstat(d.dma_buf_fd, &buffer_));
    EXPECT_EQ(1, CountReferences(buffer_));
    if (mode_ == Mode::kClones) {
      auto bad = d;
      bad.format = CEF_SHARED_VIDEO_FORMAT_NUM_VALUES;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_UNSUPPORTED,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.color_space = CEF_SHARED_VIDEO_COLOR_SPACE_NUM_VALUES;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_UNSUPPORTED,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.timestamp_us = std::numeric_limits<int64_t>::min();
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.width = 0;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.offset = std::numeric_limits<uint64_t>::max();
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.stride = d.width * 4 - 1;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.allocation_size++;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(bad, this));
      bad = d;
      bad.acquire_fence_fd = d.dma_buf_fd;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_INVALID_DESCRIPTOR,
                stream_->SendFrame(bad, this));
      EXPECT_EQ(1, CountReferences(buffer_));
    }
    if (fence_) {
      d.acquire_fence_fd = fence_->TakeFD();
      pollfd poll_fd{d.acquire_fence_fd, POLLIN, 0};
      ASSERT_EQ(0, poll(&poll_fd, 1, 0));
    }
    expected_ = mode_ == Mode::kClones ? 3 : 1;
    for (int i = 0; i < expected_; ++i) {
      ASSERT_EQ(CEF_SHARED_VIDEO_SUBMIT_ACCEPTED, stream_->SendFrame(d, this));
    }
    if (mode_ == Mode::kClones) {
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_STREAM_BACKPRESSURE,
                stream_->SendFrame(d, this));
    }
    EXPECT_EQ(1 + expected_, CountReferences(buffer_));
    EXPECT_NE(-1, fcntl(d.dma_buf_fd, F_GETFD));
    if (fence_) {
      EXPECT_EQ(0, close(d.acquire_fence_fd));
    }
    pattern.reset();
    EXPECT_EQ(expected_, CountReferences(buffer_));
    if (mode_ == Mode::kFence) {
      // Only a different stream can open the gate. The second frame on
      // the gated stream must wait even though its import can run now.
      auto second = client::VideoPattern::Create();
      ASSERT_TRUE(second);
      d = second->descriptor();
      d.frame_id = 2;
      expected_ += 2;
      ASSERT_EQ(CEF_SHARED_VIDEO_SUBMIT_ACCEPTED, stream_->SendFrame(d, this));
      stream_->Close();
      settings.stream_id = 1;
      auto other = frame->CreateSharedVideoStream(settings);
      ASSERT_TRUE(other);
      d.frame_id = 1;
      ASSERT_EQ(CEF_SHARED_VIDEO_SUBMIT_ACCEPTED, other->SendFrame(d, this));
    } else if (mode_ == Mode::kNavigateBeforeAcquire) {
      frame->LoadURL(kNext);
    }
    submitting_ = false;
  }

  void MaybeDone() {
    if (completed_ != expected_ ||
        ((mode_ == Mode::kNavigate || mode_ == Mode::kNavigateBeforeAcquire ||
          mode_ == Mode::kLoss || mode_ == Mode::kReload ||
          mode_ == Mode::kUnhandled) &&
         !observed_)) {
      return;
    }
    EXPECT_EQ(0, CountReferences(buffer_));
    DestroyTest();
  }

  CefRefPtr<CefSharedVideoStream> stream_;
  const Mode mode_;
  video_test::TestFence* const fence_;
  struct stat buffer_ = {};
  int expected_ = 0;
  int held_ = 0;
  int completed_ = 0;
  bool observed_ = false;
  bool submitting_ = false;
  bool releasing_ = false;
  bool signaled_ = false;

  IMPLEMENT_REFCOUNTING(VideoTest);
};

// All submissions use the same allocation and PTS. Hold the JS frames until
// the browser has checked every ID, without assuming delivery order.
class StreamTest final : public RoutingTestHandler,
                         public CefSharedVideoFrameCallback {
 public:
  explicit StreamTest(bool check_budget) : check_budget_(check_budget) {}

  void RunTest() override {
    pattern_ = client::VideoPattern::Create();
    if (!pattern_) {
      ADD_FAILURE() << "EGL/GBM BGRA8 producer unavailable";
      DestroyTest();
      return;
    }
    const std::string script = R"HTML(
      <script>
      const held = [];
      function send(request) { testQuery({request}); }
      function receive(frame, streamId, frameId) {
        held.push(frame);
        send(streamId + '/' + frameId + '/' + frame.timestamp);
        return true;
      }
      function releaseAll() { held.splice(0).forEach(f => f.close()); }
      </script>)HTML";
    const std::string ready = "<script>send('ready')</script>";
    CefBrowserSettings settings;
    if (check_budget_) {
      settings.shared_video_frame_budget_bytes =
          pattern_->descriptor().allocation_size + 4;
      AddResource(kChild, script + ready, "text/html");
      AddResource(kURL, script + "<iframe src='/child'></iframe>", "text/html");
    } else {
      AddResource(kURL, script + ready, "text/html");
    }
    CreateBrowserWithSettings(kURL, settings);
    SetTestTimeout(20000);
  }

  bool OnQuery(CefRefPtr<CefBrowser> browser,
               CefRefPtr<CefFrame> frame,
               int64_t query_id,
               const CefString& request,
               bool persistent,
               CefRefPtr<Callback> callback) override {
    callback->Success("");
    if (request == "ready" && !check_budget_) {
      first_ = frame->CreateSharedVideoStream(FirstSettings());
      EXPECT_TRUE(first_);
      frame->ExecuteJavaScript(
          "history.pushState(null, '', '/pushed'); location.hash = 'fragment';"
          "send('moved')",
          kURL, 0);
      return true;
    }
    if (request == "ready" || request == "moved") {
      Start(browser->GetMainFrame(), frame);
      return true;
    }
    EXPECT_EQ(0, pending_closes_);
    EXPECT_EQ(frame->IsMain(), !check_budget_ || !completed_);
    auto it = expected_.find(request.ToString());
    if (it == expected_.end()) {
      ADD_FAILURE() << "Unexpected stream/frame/timestamp "
                    << request.ToString();
      DestroyTest();
      return true;
    }
    expected_.erase(it);
    if (expected_.empty()) {
      pending_closes_ = check_budget_ ? 1 : 5;
      frame->ExecuteJavaScript("releaseAll()", frame->GetURL(), 0);
    }
    return true;
  }

  void OnComplete(cef_shared_video_frame_status_t status, bool safe) override {
    EXPECT_TRUE(CefCurrentlyOn(TID_UI));
    if (status != CEF_SHARED_VIDEO_HANDLED || !safe || pending_closes_ <= 0) {
      ADD_FAILURE() << "Unexpected completion " << status << " safe=" << safe;
      DestroyTest();
      return;
    }
    ++completed_;
    if (--pending_closes_ != 0) {
      return;
    }
    if (check_budget_ && completed_ == 1) {
      // The parent has returned its budget. The child can spend it now.
      Send(second_, 0, 1);
      return;
    }
    EXPECT_EQ(check_budget_ ? 2 : 5, completed_);
    auto main = GetBrowser()->GetMainFrame();
    CefSharedVideoStreamSettings settings;
    auto replacement = main->CreateSharedVideoStream(settings);
    EXPECT_TRUE(replacement);
    first_ = nullptr;
    EXPECT_FALSE(main->CreateSharedVideoStream(settings));
    replacement = nullptr;
    EXPECT_TRUE(main->CreateSharedVideoStream(settings));
    DestroyTest();
  }

 private:
  void Send(CefRefPtr<CefSharedVideoStream> stream,
            uint64_t id,
            uint64_t frame_id) {
    auto d = pattern_->descriptor();
    d.frame_id = frame_id;
    ASSERT_EQ(CEF_SHARED_VIDEO_SUBMIT_ACCEPTED, stream->SendFrame(d, this));
    expected_.insert(std::to_string(id) + "/" + std::to_string(frame_id) +
                     "/1234567");
  }

  CefSharedVideoStreamSettings FirstSettings() {
    CefSharedVideoStreamSettings settings;
    settings.max_pending_frames = 1;
    return settings;
  }

  void Start(CefRefPtr<CefFrame> main, CefRefPtr<CefFrame> other) {
    EXPECT_EQ(other->IsMain(), !check_budget_);
    auto settings = FirstSettings();
    if (check_budget_) {
      first_ = main->CreateSharedVideoStream(settings);
    }
    ASSERT_TRUE(first_);
    Send(first_, 0, 0);
    const auto& d = pattern_->descriptor();
    EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_STREAM_BACKPRESSURE,
              first_->SendFrame(d, this));
    first_->Close();
    first_->Close();
    EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_STREAM_CLOSED,
              first_->SendFrame(d, this));
    // The pending frame keeps ID 0 reserved in its own document.
    EXPECT_FALSE(main->CreateSharedVideoStream(settings));

    settings.stream_id =
        check_budget_ ? 0 : std::numeric_limits<uint64_t>::max();
    settings.max_pending_frames = 4;
    second_ = other->CreateSharedVideoStream(settings);
    ASSERT_TRUE(second_);
    if (!check_budget_) {
      // More than three frames can be held by the second stream alone.
      // Duplicate opaque frame IDs are legal.
      for (uint64_t id : {0ULL, 1ULL, 1ULL, 0x8000000000000001ULL}) {
        Send(second_, settings.stream_id, id);
      }
    }
    if (check_budget_) {
      // Four bytes remain. Describing one pixel cannot discount the
      // underlying allocation charged against this browser.
      auto small = d;
      small.width = small.height = 1;
      small.offset = 0;
      small.stride = small.allocation_size = 4;
      EXPECT_EQ(CEF_SHARED_VIDEO_SUBMIT_BROWSER_BACKPRESSURE,
                second_->SendFrame(small, this));
    }
    EXPECT_EQ(check_budget_ ? CEF_SHARED_VIDEO_SUBMIT_BROWSER_BACKPRESSURE
                            : CEF_SHARED_VIDEO_SUBMIT_STREAM_BACKPRESSURE,
              second_->SendFrame(d, this));
  }

  const bool check_budget_;
  std::unique_ptr<client::VideoPattern> pattern_;
  CefRefPtr<CefSharedVideoStream> first_;
  CefRefPtr<CefSharedVideoStream> second_;
  std::multiset<std::string> expected_;
  int pending_closes_ = 0;
  int completed_ = 0;
  IMPLEMENT_REFCOUNTING(StreamTest);
};

// A transferred clone can outlive the stream's document. Losing that
// document must retire the producer's allocation without invalidating the
// mailbox still borrowed by the parent.
class TransferredCloneTest final : public RoutingTestHandler,
                                   public CefSharedVideoFrameCallback {
 public:
  void RunTest() override {
    AddResource(kURL, R"HTML(
      <script>
      let held;
      window.onmessage = event => {
        held = event.data;
        document.querySelector('iframe').src = '/next';
      };
      function check() {
        const c = document.createElement('canvas').getContext('2d');
        c.drawImage(held, 0, 0);
        held.close();
        const pixel = c.getImageData(32, 16, 1, 1).data;
        testQuery({request: pixel[0] === 255 && pixel[1] === 0 &&
                            pixel[2] === 0 ? 'verified' : 'bad pixel'});
      }
      </script>
      <iframe src="/child"></iframe>)HTML",
                "text/html");
    AddResource(kChild, R"HTML(
      <script>
      function receive(frame) {
        const clone = frame.clone();
        frame.close();
        parent.postMessage(clone, location.origin, [clone]);
        return true;
      }
      testQuery({request: 'ready'});
      </script>)HTML",
                "text/html");
    AddResource(kNext, "<script>testQuery({request:'next'});</script>",
                "text/html");
    CreateBrowser(kURL);
    SetTestTimeout(15000);
  }

  bool OnQuery(CefRefPtr<CefBrowser> browser,
               CefRefPtr<CefFrame> frame,
               int64_t query_id,
               const CefString& request,
               bool persistent,
               CefRefPtr<Callback> callback) override {
    callback->Success("");
    if (request == "ready") {
      auto pattern = client::VideoPattern::Create();
      auto stream =
          frame->CreateSharedVideoStream(CefSharedVideoStreamSettings());
      if (!pattern || !stream ||
          stream->SendFrame(pattern->descriptor(), this) !=
              CEF_SHARED_VIDEO_SUBMIT_ACCEPTED) {
        ADD_FAILURE() << "Could not submit child frame";
        DestroyTest();
      }
    } else if (request == "next") {
      replaced_ = true;
      MaybeDraw();
    } else {
      EXPECT_TRUE(completed_);
      EXPECT_TRUE(replaced_);
      EXPECT_EQ("verified", request.ToString());
      DestroyTest();
    }
    return true;
  }

  void OnComplete(cef_shared_video_frame_status_t status, bool safe) override {
    EXPECT_FALSE(completed_);
    EXPECT_EQ(CEF_SHARED_VIDEO_DOCUMENT_LOST, status);
    EXPECT_FALSE(safe);
    completed_ = true;
    MaybeDraw();
  }

 private:
  void MaybeDraw() {
    if (replaced_ && completed_) {
      GetBrowser()->GetMainFrame()->ExecuteJavaScript("check()", kURL, 0);
    }
  }
  bool replaced_ = false;
  bool completed_ = false;
  IMPLEMENT_REFCOUNTING(TransferredCloneTest);
};

// Feed two independent producers with identical media timestamps. Keep each
// GPU pattern immutable for the whole run, including overlapping submissions.
class PlaybackTest final : public RoutingTestHandler,
                           public CefSharedVideoFrameCallback {
 public:
  explicit PlaybackTest(uint32_t limit) : limit_(limit) {}

  void RunTest() override {
    AddResource(kURL,
                R"HTML(
      <style>body { margin: 0 } video { width: 45vw }</style>
      <video autoplay muted></video><video autoplay muted></video>
      <script>
      function send(request) { testQuery({request}); }
      const outputs = Array.from(document.querySelectorAll('video'), video => {
        const track = new MediaStreamTrackGenerator({kind: 'video'});
        const output = {video, track, writer: track.writable.getWriter(),
                        received: 0, presented: 0};
        video.srcObject = new MediaStream([track]);
        video.requestVideoFrameCallback(function shown(now, metadata) {
          if (!output.presented) performance.mark('SharedVideoFrame.play');
          output.presented = metadata.presentedFrames;
          video.requestVideoFrameCallback(shown);
        });
        return output;
      });
      function receive(frame, streamId, frameId) {
        const out = outputs[Number(streamId)];
        if (!out || String(out.received) !== frameId ||
            frame.timestamp !== 1234567 + out.received * 33333) {
          send('unexpected stream, order or PTS');
          return false;
        }
        ++out.received;
        out.writer.write(frame).then(() => {
          performance.mark('SharedVideoFrame.write');
          if (++written === 2 * frames) setTimeout(finish, 200);
        }).catch(e => { frame.close(); send(String(e)); });
        return true;
      }
      async function finish() {
        // Let Viz return the last displayed resources before destroying
        // the players. A visible player's teardown can mark them lost.
        for (const {video} of outputs) video.hidden = true;
        await new Promise(resolve => setTimeout(resolve, 900));
        for (const {video, track, writer, presented} of outputs) {
          if (presented < 2 || video.videoWidth !== 1920 || video.videoHeight !== 1080)
            return send('video playback failed');
          // Detach first. Ending an attached track makes Chromium
          // synthesize and upload an extra black end-of-stream frame.
          video.srcObject = null;
          video.load();
          video.remove();
          await writer.close();
          track.stop();
        }
        send('done');
      }
      let written = 0;
      const frames = )HTML" +
                    std::to_string(kFrames) + "; send('ready');</script>",
                "text/html");
    CreateBrowser(kURL);
    SetTestTimeout(15000);
  }

  bool OnQuery(CefRefPtr<CefBrowser> browser,
               CefRefPtr<CefFrame> frame,
               int64_t query_id,
               const CefString& request,
               bool persistent,
               CefRefPtr<Callback> callback) override {
    callback->Success("");
    if (request == "ready") {
      for (size_t i = 0; i < producers_.size(); ++i) {
        CefSharedVideoStreamSettings settings;
        settings.stream_id = i;
        settings.max_pending_frames = limit_;
        auto& producer = producers_[i];
        producer.stream = frame->CreateSharedVideoStream(settings);
        producer.pattern = client::VideoPattern::Create(1920, 1080);
        if (!producer.stream || !producer.pattern) {
          Fail("Cannot create GPU pattern or stream");
          return true;
        }
      }
      Tick();
    } else if (request == "done") {
      stopped_ = true;
      MaybeDone();
    } else {
      Fail(request.ToString());
    }
    return true;
  }

  void OnComplete(cef_shared_video_frame_status_t status, bool safe) override {
    if (status != CEF_SHARED_VIDEO_HANDLED || !safe) {
      return Fail("Unsafe playback completion " + std::to_string(status));
    }
    ++completed_;
    MaybeDone();
  }

 private:
  static constexpr int kFrames = 45;
  struct Producer {
    std::unique_ptr<client::VideoPattern> pattern;
    CefRefPtr<CefSharedVideoStream> stream;
    int sent = 0;
    int stalls = 0;
  };

  void Tick() {
    if (failed_) {
      return;
    }
    bool pending = false;
    for (auto& producer : producers_) {
      if (producer.sent == kFrames) {
        continue;
      }
      auto d = producer.pattern->descriptor();
      d.frame_id = producer.sent;
      d.timestamp_us += producer.sent * 33333;
      const auto result = producer.stream->SendFrame(d, this);
      if (result == CEF_SHARED_VIDEO_SUBMIT_ACCEPTED) {
        producer.stalls = 0;
        if (++producer.sent == kFrames) {
          producer.stream->Close();
          continue;
        }
      } else if (result != CEF_SHARED_VIDEO_SUBMIT_STREAM_BACKPRESSURE) {
        return Fail("Unexpected submission result " + std::to_string(result));
      } else if (++producer.stalls > 60) {
        return Fail("Playback stalled after " + std::to_string(producer.sent));
      }
      pending = true;
    }
    if (pending) {
      CefPostDelayedTask(TID_UI, base::BindOnce(&PlaybackTest::Tick, this), 33);
    }
  }

  void Fail(const std::string& reason) {
    if (failed_) {
      return;
    }
    failed_ = true;
    ADD_FAILURE() << reason << " with " << limit_ << " slots";
    DestroyTest();
  }

  void MaybeDone() {
    if (!failed_ && stopped_ && completed_ == 2 * kFrames) {
      DestroyTest();
    }
  }

  const uint32_t limit_;
  std::array<Producer, 2> producers_;
  int completed_ = 0;
  bool stopped_ = false;
  bool failed_ = false;
  IMPLEMENT_REFCOUNTING(PlaybackTest);
};

void RunPlaybackCase(uint32_t limit) {
  CefRefPtr<PlaybackTest> test = new PlaybackTest(limit);
  test->ExecuteTest();
  ReleaseAndWaitForDestructor(test);
}

void RunStreamCase(bool check_budget) {
  CefRefPtr<StreamTest> test = new StreamTest(check_budget);
  test->ExecuteTest();
  ReleaseAndWaitForDestructor(test);
}

void RunVideoCase(Mode mode, video_test::TestFence* fence = nullptr) {
  CefRefPtr<VideoTest> test = new VideoTest(mode, fence);
  test->ExecuteTest();
  ReleaseAndWaitForDestructor(test);
}

}  // namespace

void CreateSharedVideoFrameTests(
    client::ClientAppRenderer::DelegateSet& delegates) {
  delegates.insert(new VideoDelegate);
}

TEST(SharedVideoFrameTest, IndependentStreamLimitsAndOpaqueIds) {
  RunStreamCase(/*check_budget=*/false);
}

TEST(SharedVideoFrameTest, BrowserBudgetAcrossDocuments) {
  RunStreamCase(/*check_budget=*/true);
}

TEST(SharedVideoFrameTest, TransferredCloneAfterDocumentLoss) {
  CefRefPtr<TransferredCloneTest> test = new TransferredCloneTest;
  test->ExecuteTest();
  ReleaseAndWaitForDestructor(test);
}

TEST(SharedVideoFrameTest, DirectPlayback3) {
  RunPlaybackCase(3);
}

TEST(SharedVideoFrameTest, DirectPlayback5) {
  RunPlaybackCase(5);
}

TEST(SharedVideoFrameTest, DirectPlayback8) {
  RunPlaybackCase(8);
}

TEST(SharedVideoFrameTest, DirectPlayback12) {
  RunPlaybackCase(12);
}

TEST(SharedVideoFrameTest, InvalidDescriptors) {
  RunVideoCase(Mode::kInvalid);
}

// Trace this separately from pixel verification to exclude test readbacks.
TEST(SharedVideoFrameTest, CanvasWithoutReadback) {
  RunVideoCase(Mode::kCanvas);
}

TEST(SharedVideoFrameTest, BackpressureClonesAndCleanup) {
  RunVideoCase(Mode::kClones);
}

TEST(SharedVideoFrameTest, CloseUnhandled) {
  RunVideoCase(Mode::kUnhandled);
}

TEST(SharedVideoFrameTest, Navigation) {
  RunVideoCase(Mode::kNavigate);
}

TEST(SharedVideoFrameTest, Reload) {
  RunVideoCase(Mode::kReload);
}

TEST(SharedVideoFrameTest, RendererLoss) {
  RunVideoCase(Mode::kLoss);
}

TEST(SharedVideoFrameTest, DelayedAcquireFence) {
  video_test::TestFence fence;
  if (!fence.Create()) {
    GTEST_SKIP() << "Requires Vulkan 1.2 with sync_file fence export";
  }
  RunVideoCase(Mode::kFence, &fence);
}

TEST(SharedVideoFrameTest, NavigationBeforeAcquire) {
  video_test::TestFence fence;
  if (!fence.Create()) {
    GTEST_SKIP() << "Requires Vulkan 1.2 with sync_file fence export";
  }
  RunVideoCase(Mode::kNavigateBeforeAcquire, &fence);
}

TEST(SharedVideoFrameTest, GpuLoss) {
  RunVideoCase(Mode::kGpuLoss);
}
#endif
