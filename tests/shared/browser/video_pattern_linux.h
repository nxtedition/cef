// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CEF_TESTS_SHARED_BROWSER_VIDEO_PATTERN_LINUX_H_
#define CEF_TESTS_SHARED_BROWSER_VIDEO_PATTERN_LINUX_H_
#pragma once

#include <memory>

#include "include/cef_frame.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
namespace client {

// One-shot GPU producer shared by cefclient and ceftests.
class VideoPattern {
 public:
  static std::unique_ptr<VideoPattern> Create(int width = 128, int height = 64);
  ~VideoPattern();
  VideoPattern(const VideoPattern&) = delete;
  VideoPattern& operator=(const VideoPattern&) = delete;

  const CefSharedVideoFrameDescriptor& descriptor() const {
    return descriptor_;
  }

 private:
  VideoPattern() = default;
  CefSharedVideoFrameDescriptor descriptor_;
};

}  // namespace client
#endif

#endif  // CEF_TESTS_SHARED_BROWSER_VIDEO_PATTERN_LINUX_H_
