// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CEF_LIBCEF_BROWSER_SHARED_VIDEO_FRAME_LINUX_H_
#define CEF_LIBCEF_BROWSER_SHARED_VIDEO_FRAME_LINUX_H_
#pragma once

#include <memory>
#include <set>
#include <vector>

#include "base/memory/raw_ref.h"
#include "base/memory/ref_counted.h"
#include "base/memory/weak_ptr.h"
#include "cef/include/cef_frame.h"
#include "cef/libcef/common/mojom/cef.mojom.h"
#include "content/public/browser/weak_document_ptr.h"
#include "mojo/public/cpp/bindings/remote.h"

namespace content {
class RenderFrameHost;
}
namespace viz {
class ContextProviderCommandBuffer;
}

// UI-thread state for a single document. Destroyed on pipe disconnect.
class CefSharedVideoFrameQueue {
 public:
  CefSharedVideoFrameQueue(
      content::RenderFrameHost& host,
      mojo::Remote<cef::mojom::RenderFrame>& remote,
      scoped_refptr<base::RefCountedData<uint64_t>> available_bytes);
  ~CefSharedVideoFrameQueue();

  bool IsFor(content::RenderFrameHost& host) const;
  CefRefPtr<CefSharedVideoStream> CreateStream(
      const CefSharedVideoStreamSettings& settings);

 private:
  class Stream;
  class Submission;

  content::RenderFrameHost* Target() const;

  const content::WeakDocumentPtr document_;
  const scoped_refptr<base::RefCountedData<uint64_t>> available_bytes_;
  std::set<uint64_t> stream_ids_;
  const raw_ref<mojo::Remote<cef::mojom::RenderFrame>> remote_;
  scoped_refptr<viz::ContextProviderCommandBuffer> provider_;
  std::vector<std::unique_ptr<Submission>> pending_;
  base::WeakPtrFactory<CefSharedVideoFrameQueue> weak_{this};
};

#endif  // CEF_LIBCEF_BROWSER_SHARED_VIDEO_FRAME_LINUX_H_
