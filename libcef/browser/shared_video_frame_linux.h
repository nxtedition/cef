// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CEF_LIBCEF_BROWSER_SHARED_VIDEO_FRAME_LINUX_H_
#define CEF_LIBCEF_BROWSER_SHARED_VIDEO_FRAME_LINUX_H_
#pragma once

#include <memory>
#include <vector>

#include "base/memory/raw_ref.h"
#include "cef/include/cef_frame.h"
#include "cef/libcef/common/mojom/cef.mojom.h"
#include "mojo/public/cpp/bindings/remote.h"

namespace content {
class RenderFrameHost;
}
namespace viz {
class ContextProviderCommandBuffer;
}

// UI-thread state tied to one RenderFrame pipe. Destroyed on disconnect.
class CefSharedVideoFrameQueue {
 public:
  explicit CefSharedVideoFrameQueue(
      mojo::Remote<cef::mojom::RenderFrame>& remote);
  ~CefSharedVideoFrameQueue();

  bool Submit(content::RenderFrameHost& host,
              const CefSharedVideoFrameDescriptor& descriptor,
              CefRefPtr<CefSharedVideoFrameCallback> callback);

 private:
  class Submission;
  const raw_ref<mojo::Remote<cef::mojom::RenderFrame>> remote_;
  scoped_refptr<viz::ContextProviderCommandBuffer> provider_;
  std::vector<std::unique_ptr<Submission>> pending_;
};

#endif  // CEF_LIBCEF_BROWSER_SHARED_VIDEO_FRAME_LINUX_H_
